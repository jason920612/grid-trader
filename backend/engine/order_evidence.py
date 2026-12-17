"""Check broker evidence before releasing reservations or correcting an execution."""
from __future__ import annotations

from dataclasses import dataclass, replace
from datetime import date, datetime, timedelta, timezone
from decimal import Decimal, InvalidOperation, ROUND_FLOOR, localcontext

from ..brokers.base import BrokerDeal, BrokerOrderUpdate, ORDER_DETAIL_INACTIVE_PENDING
from ..brokers.shioaji_common import account_digest
from .calculator import allocate, cents, decimal_amount, execution_key, ledger_number, raw_sequence
from .fill_accounting import within_limit
from .market_hours import ET_TZ, TW_TZ

EVIDENCE_KEYS = ("evidence_pending:", "price_conflict:", "deals_gross_pending:", "confirmed_fill_prefix:",
                 "confirmed_fill_value:",
                 "unverified_cancel:", "identity_conflict:", "cancel_observed_qty_e8:", "cancel_observed_qty:")


def partial_without_fill(u):
    return (u.status == "partially_filled" or "part" in u.status_detail.lower()) and not (
        u.filled_qty > 0 or (u.exact_filled_qty or 0) > 0
    )


def working(u: BrokerOrderUpdate) -> bool:
    return (u.status in ("submitted", "partially_filled") and not partial_without_fill(u)
            and u.status_detail != ORDER_DETAIL_INACTIVE_PENDING
            and "pendingsubmit" not in u.status_detail.lower().replace("_", "")
            and not (u.unproven_working or u.unverified_cancel or u.identity_conflict or u.deal_conflict
                     or u.deal_data_anomaly or u.price_conflict or u.cancel_evidence_conflict or u.has_fractional_fill)
            and (u.exact_filled_qty is None or u.exact_filled_qty == u.filled_qty))


def cancelling(o):
    return bool(o.user_cancel_requested or o.cancel_attempts or o.status == "cancel_pending"
                or o.closure_cancel_date or o.mkt_reprice_requested)


def account_matches(db, order_id, identity, *, bind=False):
    """Only a digest is durable. Never replace an earlier binding on a later poll."""
    key = "order_acct:" + order_id
    digest = account_digest(identity)
    with db.atomic():
        previous = db.get_kv(key)
        if previous is not None and previous != digest:
            return False
        if db.active_mode in ("shioaji_live", "shioaji_tw_live"):
            if not digest or len(identity) != 3 or not all(identity):
                return False
            if previous is None:
                saved = db.get_order_by_id(order_id)
                if saved and saved.status in ("cancelled", "expired", "rejected", "filled"):
                    return False
            if not db.verify_live_account(db.active_mode, digest, allow_pin=False, check_conflicts=previous is None):
                return False
        if bind and digest and previous is None:
            db.set_kv(key, digest)
        return True


def owns(o, u, *, require_day=False, fallback_day="", unbound=False):
    if not unbound and (not o.broker_order_id or o.broker_order_id != u.broker_order_id):
        return False
    if not (o.action == u.action
            and u.lot_multiplier in (None, 1 if o.quantity < 1000 else 1000)
            and u.symbol and u.symbol.upper().removesuffix(".TW") == o.symbol.upper().removesuffix(".TW")
            and (o.quantity == u.order_qty or (u.tw_auto_cancel and u.order_qty == 0))
            and (not u.tw_auto_cancel or o.tif in ("IOC", "FOK"))
            and not u.identity_conflict):
        return False
    if not u.trade_date_ymd:
        return not require_day
    try:
        day = date.fromisoformat(u.trade_date_ymd).isoformat()
    except ValueError:
        return False
    expected = o.effective_et_date or o.submitted_et_date or fallback_day
    return day == expected[:10] if expected else not require_day


def remember_quantity(db, order, update, *, fallback_day=""):
    if (not owns(order, update, unbound=not order.broker_order_id, require_day=update.sdk_report,
                 fallback_day=fallback_day)
            or not matching_deal_session(order, update, fallback_day)
            or not account_matches(db, order.id, update.account_identity)):
        return
    qty = decimal_amount(update.exact_filled_qty if update.exact_filled_qty is not None else update.filled_qty)
    if qty.is_finite() and 0 < qty <= order.quantity and qty >= quantity_floor(db, order):
        db.set_kv("cancel_observed_qty_e8:" + order.id, str(int(qty * 10**8)))
        db.set_kv("cancel_observed_qty:" + order.id, str(int(qty)))


def incomplete_deals(u):
    n = u.exact_filled_qty if u.exact_filled_qty is not None else u.filled_qty
    return (u.unpriced_deals_present or u.priced_filled_qty not in (0, n) or u.deals_qty not in (0, n)
            or bool(n and (u.price_is_tentative or u.avg_price_is_fallback or u.deal_data_anomaly)))


@dataclass(frozen=True)
class FillSlice:
    order_id: str
    deal: BrokerDeal
    index: int
    cumulative_qty: int
    prior_value: Decimal
    value: Decimal
    created_at: str
    seq: str | None
    deals: tuple[BrokerDeal, ...]

    @property
    def sort_key(self):
        return execution_key(self.created_at, self.seq, self.order_id, self.deal.orig_idx)

    def prefix(self, report):
        """Retain the terminal status and cancellation evidence only on the last slice."""
        qty = self.cumulative_qty
        avg = allocate(self.value, 1, qty, 8)
        final = qty == report.filled_qty
        deals = self.deals[:self.index + 1]
        return replace(
            report, deals=deals, filled_qty=qty, exact_filled_qty=qty, deals_qty=qty,
            priced_filled_qty=Decimal(qty), avg_fill_price=ledger_number(avg), exact_avg_fill_price=avg,
            exact_cum_value=allocate(self.value, places=4), exact_cum_gross=allocate(self.value),
            raw_avg_fill_price=avg if final else None, sdk_deal_avg=report.sdk_deal_avg if final else None,
            deal_min_price=report.deal_min_price if final else None, deal_max_price=report.deal_max_price if final else None,
            status=report.status if final else "partially_filled",
            status_detail=report.status_detail if final else "", message=report.message if final else "",
            unverified_cancel=final and report.unverified_cancel, unproven_working=final and report.unproven_working,
            price_corroborated=final and report.price_corroborated,
        )


def ordered_deals(order, deals):
    return tuple(sorted(deals, key=lambda d: execution_key(d.ts_utc_ms or 0, d.seq, order.id, d.orig_idx)))


def deal_time(deal):
    if type(deal.ts_utc_ms) is not int or deal.ts_utc_ms <= 0:
        return None
    try:
        return (datetime(1970, 1, 1, tzinfo=timezone.utc) + timedelta(milliseconds=deal.ts_utc_ms)).isoformat()
    except OverflowError:
        return None


def matching_deal_session(order, report, fallback_day=""):
    day = order.effective_et_date or order.submitted_et_date or report.trade_date_ymd or fallback_day
    if not day:
        return True
    if any(d != day for d in report.deal_market_dates):
        return False
    zone = TW_TZ if report.lot_multiplier is not None or order.broker_type.startswith("shioaji_tw") else ET_TZ
    for deal in report.deals:
        if deal.ts_utc_ms is not None:
            stamp = deal_time(deal)
            if not stamp or datetime.fromisoformat(stamp).astimezone(zone).date().isoformat() != day:
                return False
    return True


def fill_slices(order, report):
    """Require complete priced prefixes and whole-share boundaries for every new execution."""
    if (not report.deals or incomplete_deals(report) or report.has_fractional_fill
            or report.exact_filled_qty not in (None, report.filled_qty)
            or report.identity_conflict or report.deal_conflict or report.price_conflict
            or report.cancel_evidence_conflict or report.filled_qty > order.quantity
            or not matching_deal_session(order, report)):
        return []
    booked = order.filled_quantity
    if any(type(d.ts_utc_ms) is not int or d.ts_utc_ms <= 0 for d in report.deals):
        return []
    deals = ordered_deals(order, report.deals)
    us = report.lot_multiplier is None and not order.broker_type.startswith("shioaji_tw")
    if booked and order.tentative_fill_price:
        # The SDK can consolidate two observations into one timed deal.
        # Split only an unconfirmed boundary, keeping both pieces' provenance.
        seen = Decimal(0)
        for i, deal in enumerate(deals):
            size = decimal_amount(deal.quantity)
            if not size.is_finite() or size <= 0 or (not us and size != int(size)):
                return []
            if seen < booked < seen + size:
                first = booked - seen
                deals = (*deals[:i], replace(deal, quantity=first),
                         replace(deal, quantity=size - first), *deals[i + 1:])
                break
            seen += size
    result = []
    qty = value = prior_qty = prior = Decimal(0)
    with localcontext() as ctx:
        ctx.prec = 64
        for i, deal in enumerate(deals):
            if not deal.quantity or not deal.price:
                return []
            q, p = decimal_amount(deal.quantity), decimal_amount(deal.price)
            if not q.is_finite() or q <= 0 or (not us and q != int(q)) or not within_limit(order, p, 1):
                return []
            qty += q
            value += q * p
            # Keep the raw prices and exact running value. Only book when the
            # complete group reaches whole shares, at its last execution time.
            if qty != int(qty):
                continue
            if qty <= booked:
                if qty == booked and not order.tentative_fill_price and (
                        cents(value) != order.notional_usd or ledger_number(value) != order.cum_filled_value_usd):
                    return []
            else:
                created = deal_time(deal)
                if not created or prior_qty < booked or qty > report.filled_qty or allocate(value) <= allocate(prior):
                    return []
                size = qty - prior_qty
                group = deal if size == q else replace(deal, quantity=size, price=(value - prior) / size)
                result.append(FillSlice(order.id, group, i, int(qty), prior, value, created,
                                        raw_sequence(deal.seq), deals))
            prior, prior_qty = value, qty
    if qty != report.filled_qty or not result:
        return []
    expected = ((report.exact_cum_value, allocate(value, places=4)),
                (report.exact_cum_gross, allocate(value)),
                (report.exact_avg_fill_price, allocate(value, 1, qty, 8)))
    if any(given is not None and decimal_amount(given) != actual for given, actual in expected):
        return []
    return result


def missing_deal_time(db, order, update, *, paper):
    if not update.deals or incomplete_deals(update):
        return False
    times = [deal_time(d) for d in update.deals]
    if all(times):
        return False
    if (any(times) or not all(d.seq for d in update.deals)
            or (update.sdk_report and order.broker_type.startswith("shioaji"))):
        return True
    if paper:
        return False  # Legacy simulated snapshots can be purely sequence-based.
    if len(times) != 1:
        return True
    if order.filled_quantity and (
            update.filled_qty != order.filled_quantity or len(db.list_order_fills(order.id)) != 1):
        return True
    # An isolated sequence-only legacy report is unsafe once timed executions
    # have established a competing monthly allocation or a sale basis.
    month = (update.trade_date_ymd or order.created_at)[:7]
    with db.atomic() as conn:
        return bool(conn.execute("""
            SELECT 1 FROM order_fills f WHERE f.order_id<>? AND substr(f.created_at,1,7)=?
              AND NOT EXISTS (SELECT 1 FROM kv_store WHERE key='untimed_fill:' || f.id)
            LIMIT 1
        """, (order.id, month)).fetchone())


def record_placement(db, order, result):
    """Keep the placement observation even if acknowledgment and settlement arrive in later polls."""
    u = getattr(result, "initial_update", None)
    if not u:
        return
    bid = (result.broker_order_id or "").strip()
    order.broker_order_id = bid
    with db.atomic():
        if (u.broker_order_id != bid or not owns(order, u, unbound=not bid, require_day=not bid or u.sdk_report)
                or not matching_deal_session(order, u)
                or not account_matches(db, order.id, u.account_identity, bind=True)):
            db.set_kv("identity_conflict:" + order.id, "placement")
        else:
            remember_quantity(db, order, u)
            if u.has_fractional_fill and u.exact_filled_qty:
                order.last_fractional_qty = u.exact_filled_qty
            if incomplete_deals(u) or u.deal_conflict:
                order.pricing_requires_deals = True
            if order.pricing_requires_deals or u.filled_qty or u.exact_filled_qty:
                db.set_kv("deals_gross_pending:" + order.id, "placement")
            if u.price_conflict:
                db.set_kv("price_conflict:" + order.id, "corroboration")
        db.save_order(order)


def proven(u, require_deals):
    n = u.filled_qty
    if (not n or u.price_is_tentative or u.avg_price_is_fallback
            or (not u.deals_qty and not u.priced_filled_qty and any(
                p is not None for p in (u.deal_min_price, u.deal_max_price, u.sdk_deal_avg)))
            or u.unpriced_deals_present or u.deal_data_anomaly or u.deal_conflict or u.price_conflict
            or u.cancel_evidence_conflict or u.has_fractional_fill or u.priced_filled_qty not in (0, n)
            or u.deals_qty not in (0, n) or u.exact_filled_qty not in (None, n)):
        return False
    if not u.exact_avg_fill_price:
        if u.priced_filled_qty or u.deals_qty != n:
            return False
        if not u.exact_cum_gross or u.exact_cum_gross <= 0:
            return False
        if u.avg_fill_price and abs(allocate(u.avg_fill_price, n) - decimal_amount(u.exact_cum_gross)) > Decimal(n + 100).scaleb(-4):
            return False
        return (u.exact_cum_value is None or
                abs(allocate(u.exact_cum_value) - decimal_amount(u.exact_cum_gross)) <= Decimal(".01"))
    if require_deals and u.priced_filled_qty != n and not (u.deals_qty == n and u.exact_cum_gross):
        return False
    mean = decimal_amount(u.exact_avg_fill_price)
    if not mean.is_finite() or allocate(mean, places=4) <= 0:
        return False
    lower = mean.quantize(Decimal(".0001"), rounding=ROUND_FLOOR)
    upper = lower if lower == mean else lower + Decimal(".0001")
    if u.avg_fill_price and decimal_amount(u.avg_fill_price) not in (lower, upper):
        return False
    if u.price_corroborated and u.raw_avg_fill_price and decimal_amount(u.raw_avg_fill_price) != mean:
        return False
    for amount, places in ((u.exact_cum_value, 4), (u.exact_cum_gross, 2)):
        if amount is None:
            continue
        units = 1 + n // 2000000 if places == 2 else max(2, 1 + (n + 9999) // 10000)
        tolerance = Decimal(units).scaleb(-places)
        if (not decimal_amount(amount).is_finite() or amount <= 0 or
                abs(allocate(amount, places=places) - allocate(mean, n, 1, places)) > tolerance):
            return False
    return True


def quantity_floor(db, o):
    try:
        return max(decimal_amount(o.last_fractional_qty or 0), Decimal(o.filled_quantity),
                   Decimal(db.get_kv("cancel_observed_qty:" + o.id) or 0),
                   Decimal(db.get_kv("cancel_observed_qty_e8:" + o.id) or 0).scaleb(-8))
    except InvalidOperation:
        return Decimal("Infinity")


def direct_avg(o, u) -> bool:
    """Only plain legacy non-SDK reports carry an authoritative display average without SDK evidence."""
    return (not o.pricing_requires_deals and not u.sdk_report and not u.deals_qty
            and not u.priced_filled_qty and not u.unpriced_deals_present and not u.has_fractional_fill
            and all(x is None for x in (u.exact_filled_qty, u.raw_avg_fill_price, u.exact_avg_fill_price,
                                         u.exact_cum_value, u.exact_cum_gross, u.deal_min_price,
                                         u.deal_max_price, u.sdk_deal_avg))
            and bool(u.avg_fill_price and u.avg_fill_price > 0))


def check_update(db, o, report, *, paper, fallback_day=""):
    """Return a normalized copy and an optional reason to quarantine. Never mutate the poll cache."""
    u = replace(report)
    if u.deal_data_anomaly and not cancelling(o):
        u.unverified_cancel = False
    uncertain = (o.status in ("needs_review", "unknown", "pending_submit")
                 or db.get_kv("identity_conflict:" + o.id))
    economic = u.filled_qty > 0 or u.has_fractional_fill or u.status in ("filled", "rejected", "cancelled")
    # A reused broker ID alone must never settle a live SDK execution or release a paused basket.
    require_day = not paper and (
        ((economic or u.unverified_cancel) and u.sdk_report) or (uncertain and u.status != "unknown")
    )
    if (not owns(o, u, require_day=require_day, fallback_day=fallback_day)
            or not account_matches(db, o.id, u.account_identity)):
        u.identity_conflict = True
        return u, "券商回報與本機委託不符或缺少交易日、標的、方向或股數。未變更帳款，請核對券商成交明細。"
    if not matching_deal_session(o, u, fallback_day):
        u.deal_data_anomaly = u.deal_conflict = True
        return u, "成交時間與委託交易日不符，未變更帳款。系統將重新核對券商明細。"
    if not u.cancel_conserved():
        u.status = "unknown"
        u.unverified_cancel = True
        return u, "券商回報的成交與撤銷股數合計不符，仍保留圈存。系統會繼續核對，請查看券商委託明細。"
    if partial_without_fill(u):
        return u, "券商回報部分成交但無成交股數，保留圈存待核對。"
    n = u.filled_qty
    exact = decimal_amount(u.exact_filled_qty if u.exact_filled_qty is not None else n)
    if not exact.is_finite() or n < 0 or n > o.quantity or exact > o.quantity or int(exact) != n:
        u.deal_data_anomaly = True
        return u, "券商成交股數異常，已鎖定待人工核對"
    if exact != n:
        u.has_fractional_fill = True
    if u.deal_data_anomaly or u.unpriced_deals_present or u.priced_filled_qty not in (0, n) or u.deals_qty not in (0, n):
        o.pricing_requires_deals = True
    if u.deals_qty > exact or u.priced_filled_qty > exact or min(u.deals_qty, u.priced_filled_qty) < 0:
        u.deal_data_anomaly = True
    if u.deal_data_anomaly or u.deal_conflict or u.price_conflict or u.cancel_evidence_conflict:
        if u.price_conflict:
            return u, "券商成交價格不一致，仍保留圈存。系統會重新核對，如持續異常請比對券商逐筆成交明細。"
        return u, "券商成交明細衝突或數值異常，仍保留圈存。系統會重新核對，請查看券商成交及撤單明細。"
    if exact < quantity_floor(db, o):
        return u, "券商結案股數低於先前已確認或觀察到的股數，未解除圈存。請核對成交與撤單明細。"
    # An unverified aggregate cannot establish price, but it can still contradict the order limit.
    if (any(p is not None and not within_limit(o, p, 1) for p in (u.deal_min_price, u.deal_max_price, u.sdk_deal_avg))
            or (n and not u.has_fractional_fill and (u.exact_cum_value is not None or u.exact_cum_gross is not None)
                and not within_limit(o, u.exact_avg_fill_price or o.limit_price or None, n,
                                     u.exact_cum_value, u.exact_cum_gross))):
        return u, "成交均價或新增成交價格與原限價不符，帳款未變更，仍保留圈存。請核對成交明細。"

    verified = proven(u, o.pricing_requires_deals)
    if verified:
        if u.priced_filled_qty == n:
            u.deals_qty = n
        if not u.avg_fill_price:
            u.avg_fill_price = ledger_number(u.exact_avg_fill_price or allocate(u.exact_cum_gross, 1, n, 8))
    if verified and n == o.filled_quantity and not o.tentative_fill_price:
        if (u.avg_fill_price != o.fill_price or
                (u.exact_cum_value is not None and ledger_number(u.exact_cum_value) != o.cum_filled_value_usd) or
                (u.exact_cum_gross is not None and cents(u.exact_cum_gross) != o.notional_usd)):
            o.review_kind = "price_conflict"
            o.tentative_fill_price = True
    price_lock = db.get_kv("price_conflict:" + o.id)
    terminal = u.status in ("cancelled", "rejected", "filled")
    if price_lock or o.review_kind == "price_conflict":
        if not (verified and (u.price_corroborated or price_lock == "cancel_evidence")
                and owns(o, u, require_day=True, fallback_day=fallback_day)
                and not u.unverified_cancel and not u.unproven_working and not o.last_fractional_qty
                and not o.manual_fill_reversed and (terminal or (working(u) and not db.get_kv("unverified_cancel:" + o.id)))):
            u.price_conflict = price_lock != "cancel_evidence"
            return u, "券商成交價待確認，已保留圈存。系統將重新核對成交明細。"
    # Only plain legacy reports carry an authoritative display average without SDK evidence.
    is_direct = direct_avg(o, u)
    if n and not verified and (not is_direct or u.avg_price_is_fallback or u.price_is_tentative):
        if not is_direct or u.avg_price_is_fallback:
            u.avg_price_is_fallback = True
            u.avg_fill_price = o.limit_price
        u.price_is_tentative = True
        u.exact_avg_fill_price = u.exact_cum_value = u.exact_cum_gross = None
    if u.unverified_cancel and n == o.filled_quantity:
        return u, "券商撤單結果尚未確認，仍保留圈存。"
    return u, None
