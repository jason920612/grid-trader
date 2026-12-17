"""TW settlement reconciliation. Monetary amounts here are TWD, including signed sale proceeds."""
import json
from collections import defaultdict
from dataclasses import dataclass
from datetime import date, timedelta
from decimal import Decimal

from .calculator import allocate, cents, decimal_amount, statutory_fee
from .market_hours import TW_TZ, tw_add_settlement_days, tw_equity_fill_settlement_date


def remaining_buy_reserve(engine, order, price):
    """Apply the minimum once to the original lot, including executions at improved prices."""
    pending = allocate(price, max(order.quantity - order.filled_quantity, 0))
    if not pending:
        return 0.0
    booked = order.notional_usd if order.filled_quantity else 0
    gross = pending + decimal_amount(booked)
    lot = "Common" if order.quantity >= 1000 else "IntradayOdd"
    full = engine._calc_fees("BUY", order.quantity, gross / order.quantity,
                             symbol=order.symbol, actual_order_lot=lot)
    return max(float(pending), cents(full.buy_cash_reserve_net, -booked, -order.booked_fee_usd))


def committed_buy(engine, order):
    """Include booked debits and the statutory fee still needed on this lot."""
    spent = cents(order.notional_usd, order.booked_fee_usd) if order.filled_quantity else 0
    if order.status not in ("filled", "cancelled", "rejected", "expired") and order.quantity > order.filled_quantity:
        return cents(spent, remaining_buy_reserve(engine, order, order.limit_price))
    if not order.filled_quantity:
        return 0
    return cents(order.notional_usd, max(order.booked_fee_usd, statutory_fee(order.quantity, order.notional_usd)))


def settlement_fills(db, now, *, include_past=False):
    """Charge the statutory minimum once per order, side and settlement date."""
    groups = {}
    since = "" if include_past else (now - timedelta(days=28)).isoformat()
    for r in db.list_recent_order_fills(since):
        if r["action"] not in ("BUY", "SELL"):
            continue
        created = r["created_at"]
        session = (r.get("session_date") or "")[:10]
        if session:
            try:
                created = date.fromisoformat(session).isoformat() + "T12:00:00+08:00"
            except ValueError:
                pass
        day = tw_equity_fill_settlement_date(created)
        key = ("order:" + r["order_id"] if r["order_id"] else r["fallback_id"], day, r["action"])
        if key not in groups:
            groups[key] = dict(r, created_at=created, settlement=day, delta_qty=0,
                               notional_usd=Decimal(0), fee_usd=Decimal(0))
        group = groups[key]
        group["delta_qty"] += r["delta_qty"]
        for field in ("notional_usd", "fee_usd"):
            group[field] += decimal_amount(r[field])
    for g in groups.values():
        qty = g.get("order_qty") or g["delta_qty"]
        g["minimum"] = 20 if qty >= 1000 else 1
        g["commission"] = statutory_fee(qty, g["notional_usd"])
        yield g


@dataclass(frozen=True)
class TwCombinedPayable:
    statutory: float
    recorded: float
    net_for_reconcile: float
    net_for_reconcile_statutory: float
    unposted_sell_only: float
    has_reconcile_net: bool
    t0_unconfirmed: bool


def civil_date(raw):
    try:
        return date.fromisoformat(str(raw).strip()[:10].replace("/", "-"))
    except ValueError:
        return None


def _date_key(row, today):
    day = civil_date(row.date)
    if day:
        return day
    if type(row.t_day) is int and 0 <= row.t_day <= 5:
        return tw_add_settlement_days(today, row.t_day)
    if row.amount:
        raise ValueError("券商 T+2 未交割款明細缺少有效日期，系統會重新核對，請稍後再同步。")
    return None


def posted_dates(balance, today):
    return {_date_key(row, today) for row in balance.settlement_rows if row.amount}


def open_buy_filled_fee_overlap(engine, post_snap_ids, exclude_order_id=None):
    """The open reserve and the bank payable both include the filled lot's commission gap."""
    total = unconfirmed = 0
    for order in engine.db.list_reserved_orders():
        if (order.action != "BUY" or not 0 < order.filled_quantity < order.quantity
                or exclude_order_id and exclude_order_id in (order.id, order.broker_order_id)):
            continue
        gap = cents(statutory_fee(order.quantity, order.notional_usd), -order.booked_fee_usd)
        if gap <= 0:
            continue
        overlap = min(gap, remaining_buy_reserve(engine, order, order.limit_price))
        total = cents(total, overlap)
        if order.id in post_snap_ids or order.status in ("pending_submit", "unknown", "needs_review"):
            unconfirmed = cents(unconfirmed, overlap)
    return total, unconfirmed



def _watch(day, side, bank, amount, tolerance, surplus, deficit, confirmed=False):
    def raw(x):
        return int(decimal_amount(x) * 10000)

    return dict(date=day.isoformat(), side=side, pre_10_bank_raw=raw(bank), t0_pay_raw=raw(amount),
                t0_drop_tol_raw=raw(tolerance), pre_10_surplus_raw=raw(surplus),
                pre_10_had_deficit=deficit, debit_confirmed=confirmed)


def _load(db, key, default):
    try:
        value = json.loads(db.get_kv(key) or "null")
        return value if isinstance(value, type(default)) else default
    except ValueError:
        return default


def _posting_state(db, bal, now, daily, posted, unkeyed, commissions, pay, recv, pay_in_bank, recv_in_bank):
    """Match today's bank movement against the saved pre-posting balance and expected surplus."""
    today = now.date()
    tomorrow = tw_add_settlement_days(today, 1)
    rec, stat, sell = daily.get(today, (0, 0, 0))
    debit = max(pay, stat - sell, 0)
    credit = 0 if debit else (recv or max(sell - rec, 0))
    early = now.hour < 10
    include = bool(early or pay_in_bank or recv_in_bank)
    if not (debit or credit or posted.get(tomorrow)):
        return include, False

    pools = db.get_pools()
    expected = decimal_amount(cents(pools.broker_cash_usd, max(pools.skimmed_cash_pool_usd, 0)))
    bank = decimal_amount(bal.total_cash_usd if bal.total_cash_usd is not None else bal.available_cash_usd)
    future = unkeyed + sum(v for d, v in posted.items() if d != today)
    future_fees = 0
    for day, (booked, reserve, sales) in daily.items():
        if day == today:
            continue
        if day in posted:
            future_fees += reserve - booked + commissions[day]
        else:
            future += sales - booked
    surplus = bank + future - expected
    negative = pools.broker_cash_usd < 0
    pending = False
    if debit or credit:
        amount = debit or credit
        sign = -1 if debit else 1
        side = "pay" if debit else "recv"
        fee_gap = stat - rec + commissions[today]
        tolerance = 5 if (pay if debit else recv) else 5 + fee_gap
        key, next_key = "tw_t0_settlement_watch", "tw_t1_next_settlement_watch"
        watch = {}
        for name in (key, next_key):
            candidate = _load(db, name, {})
            if (candidate.get("date") == today.isoformat() and candidate.get("side", "pay") == side
                    and candidate.get("t0_pay_raw", 0) > 0):
                watch = candidate
                break
        def read_amount(field):
            return Decimal(watch.get(field, 0)).scaleb(-4)
        prev = read_amount("pre_10_bank_raw")
        size = read_amount("t0_pay_raw")
        tol = read_amount("t0_drop_tol_raw") or tolerance
        margin = max(5, tol + fee_gap + future_fees)
        previous_ok = not watch.get("pre_10_had_deficit", True)
        change = sign * (bank - prev)
        exact = (previous_ok and "pre_10_surplus_raw" in watch and (not debit or prev >= size)
                 and 0 < change <= size + tol and change >= (size if size <= tol else size - tol)
                 and abs(surplus - read_amount("pre_10_surplus_raw")) <= margin and surplus >= -margin)
        dates = _load(db, "tw_t0_confirmed_dates", [])
        confirmed = today.isoformat() in dates or (watch.get("debit_confirmed") and amount <= size + tol)
        cold_debit = (debit and not early and not include and not previous_ok and not negative and
                      bank >= amount > 2 * margin and abs(surplus) <= margin)
        if early:
            matched = confirmed or (exact and not negative)
        elif debit:
            matched = not include and (confirmed or (exact and not negative) or cold_debit)
        else:
            matched = not recv_in_bank and (confirmed or exact or surplus >= -margin)
        if matched:
            include = False
            if today.isoformat() not in dates:
                with db.atomic():
                    if not confirmed:
                        if exact:
                            watch["debit_confirmed"] = True
                            db.set_kv(key, json.dumps(watch))
                        elif cold_debit:
                            db.set_kv(key, json.dumps(_watch(today, side, bank + amount, amount, tolerance,
                                                             surplus, False, True)))
                    db.set_kv("tw_t0_confirmed_dates", json.dumps(sorted(dates + [today.isoformat()])[-14:]))
        else:
            pending = True
            include = bool(early or debit)
            before = surplus + sign * amount
            deficit = bool(negative or (debit and bank < amount) or before < -margin)
            jump = credit and ((previous_ok and bank > prev + tol) or before > margin)
            if early and not jump and not exact and not confirmed and (not previous_ok or not deficit):
                db.set_kv(key, json.dumps(_watch(today, side, bank, amount, tolerance, before, deficit)))
    following = posted.get(tomorrow)
    if following and not negative and (not pending or not early):
        deficit = (following < 0 and bank < -following) or surplus < -5 - future_fees
        if not deficit or bank > 0:
            db.set_kv("tw_t1_next_settlement_watch", json.dumps(_watch(
                tomorrow, "pay" if following < 0 else "recv", bank, abs(following), 5, surplus, deficit)))
    return include, pending


def combined_payable(db, bal, now):
    """Only net dated settlements once posted. Unposted credits never fund a new buy."""
    tw_now = now.astimezone(TW_TZ)
    today = tw_now.date()
    t2 = tw_add_settlement_days(today, 2)
    local = defaultdict(lambda: [Decimal(0), Decimal(0), Decimal(0)])
    commissions = defaultdict(int)
    for fill in settlement_fills(db, now):
        day = fill["settlement"]
        if day and day < today:
            continue
        gross, fee = max(fill["notional_usd"], 0), max(fill["fee_usd"], 0)
        totals = local[day]
        if fill["action"] == "BUY":
            totals[0] += gross + fee
            totals[1] += gross + max(fee, fill["commission"])
        else:
            totals[2] += gross - fee
            commissions[day] += fill["commission"]

    posted = defaultdict(Decimal)
    rec = stat = net = net_stat = credit = Decimal(0)
    broker_pay = max(decimal_amount(bal.pending_payable_usd), -decimal_amount(bal.pending_settlement_usd), 0)
    broker_recv = max(decimal_amount(bal.pending_receivable_usd), decimal_amount(bal.pending_settlement_usd), 0)
    rows = getattr(bal, "settlement_rows", ())
    pay = recv = other_pay = other_recv = past_pay = past_recv = Decimal(0)
    for row in rows:
        amount = decimal_amount(row.amount)
        if not amount.is_finite() or (row.currency and row.currency.upper() not in ("TWD", "NTD")):
            raise ValueError("券商 T+2 未交割款明細暫無法確認")
        day = _date_key(row, today)
        if day is None:
            continue  # Only an undated zero placeholder can reach this point.
        if day is not None and day < today:
            past_pay += max(-amount, 0)
            past_recv += max(amount, 0)
            continue
        if not amount:
            buy, _, sale = local.get(day, (0, 0, 0))
            if (day == t2 and tw_now.hour < 17) or (buy > 0 and sale <= 0):
                continue
        if day == today:
            pay += max(-amount, 0)
            recv += max(amount, 0)
        else:
            other_pay += max(-amount, 0)
            other_recv += max(amount, 0)
        posted[day] += amount

    penny = Decimal(".01")
    include, t0_unconfirmed = _posting_state(
        db, bal, tw_now, local, posted, net, commissions, pay, recv,
        pay and broker_pay > other_pay + past_pay + penny,
        recv and broker_recv > other_recv + past_recv + penny,
    )
    if not include:
        posted.pop(today, None)
        local.pop(today, None)
        past_pay += pay
        past_recv += recv
    if past_pay and broker_pay > other_pay + penny:
        broker_pay = max(other_pay, broker_pay - past_pay)
    if past_recv and broker_recv > other_recv + penny:
        broker_recv = max(other_recv, broker_recv - past_recv)
    has_net = bool(posted or net or not (broker_pay or broker_recv))
    for day in posted.keys() | local.keys():
        recorded, statutory, sell = local[day]
        if day in posted:
            bank = posted[day]
            rec += max(-bank, recorded - sell, 0)
            stat += max(-bank, statutory - sell, 0)
            has_local = bool(recorded or statutory or sell)
            net += min(bank, sell - recorded) if has_local else bank
            net_stat += min(bank, sell - statutory) if has_local else bank
        else:
            rec += recorded + max(-sell, 0)
            stat += statutory + max(-sell, 0)
            net += sell - recorded
            net_stat += sell - statutory
            credit += max(sell, 0)
    if not rows and not has_net:
        net = net_stat = 0
        credit = max(credit - broker_recv, 0)
    return TwCombinedPayable(cents(max(stat, broker_pay)), cents(max(rec, broker_pay)),
                             cents(net), cents(net_stat), cents(credit), has_net, t0_unconfirmed)
