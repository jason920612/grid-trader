"""Shioaji v1.8.0 pitfalls shared by the TW (S) and US (H) adapters.

- `OrderStatus.Inactive` = non-blocking placement not yet acknowledged -> "unknown" (NEVER "cancelled").
- `AccountBalance.status` is a `FetchStatus`; `Unfetch`/`Fetching` carry a placeholder 0 balance -> unavailable.
- Named exceptions: `SystemMaintenance` (HTTP 503, definitely not sent -> retryable), `CaExpiredError` (CA expired),
  `OrderOutcomeUnknownError` (HTTP 409, may exist upstream -> unknown / reconcile, never resend).
"""

from __future__ import annotations

import hashlib
import json
import logging
import math
import re
from dataclasses import replace
from datetime import date, datetime, timedelta, timezone
from decimal import Decimal, InvalidOperation, ROUND_FLOOR, ROUND_HALF_EVEN, ROUND_HALF_UP, localcontext
from typing import Any, Optional

from ..engine.calculator import execution_key
from ..engine.market_hours import ET_TZ, TW_TZ
from .base import (
    BrokerDeal, BrokerOrderUpdate, ORDER_DETAIL_INACTIVE_PENDING,
    BROKER_ERROR_CA_EXPIRED,
    BROKER_ERROR_OUTCOME_UNKNOWN,
    BROKER_ERROR_RATE_LIMITED,
    BROKER_ERROR_SYSTEM_MAINTENANCE,
)

CA_EXPIRY_WARNING_DAYS = 30
SYSTEM_MAINTENANCE_BLOCK_SEC = 60.0


def _status_token(raw):
    token = str(getattr(raw, "value", raw) or "").strip().lower()
    if token.startswith(("status.", "orderstatus.")):
        token = token.split(".", 1)[1]
    return token.translate(str.maketrans("", "", "_- \t"))


def map_shioaji_status(raw_status: str, filled_qty: Decimal | int, order_qty: Decimal | int) -> str:
    s = _status_token(raw_status)
    if s == "filled":
        return "filled"
    if s in ("partfilled", "partiallyfilled", "inactive"):
        return "partially_filled" if filled_qty > 0 else "unknown"
    if s in ("cancelled", "canceled", "expired"):
        return "cancelled"
    if s in ("failed", "rejected"):
        return "rejected"
    if s in ("pendingcancel", "pendingcancelation", "pendingcancellation", "cancelling", "canceling",
             "cancelsubmitted", "cancelrequested", "cancelsent", "precancel", "waitcancel", "cancelpending"):
        return "partially_filled" if filled_qty > 0 else "submitted"
    if "cancel" in s or "expire" in s:
        return "unknown"
    if order_qty > 0 and filled_qty >= order_qty:
        return "filled"
    if filled_qty > 0:
        return "partially_filled"
    return "submitted" if s in ("submitted", "presubmitted", "working", "open") else "unknown"


def is_inactive_status(raw_status: str) -> bool:
    return _status_token(raw_status) == "inactive"


def _number(value: Any) -> Decimal | None:
    try:
        number = Decimal(str(value))
        if number.is_finite() and 0 <= number < 10**11 and number == number.quantize(Decimal("1e-8")):
            return number
    except (ValueError, InvalidOperation):
        pass
    return None


def account_identity(account) -> tuple[str, str, str]:
    def field(name):
        value = getattr(account, name, None)
        return str(getattr(value, "value", value) or "").strip()
    return field("account_type").upper().rsplit(".", 1)[-1], field("broker_id"), field("account_id")


def account_digest(identity):
    if not identity or not any(identity):
        return None
    return hashlib.sha256(json.dumps(identity, separators=(",", ":")).encode()).hexdigest()


def owns_account(account, actual, market_type, require_branch=False):
    if actual[0] and actual[0] != market_type:
        return False
    if account is None:
        return not require_branch  # Unbound offline parser.
    expected = account_identity(account)
    if require_branch or expected[1]:
        return all(expected) and expected == actual
    return bool(expected[2] and expected == actual)


def account_error(broker, account, kind):
    identity = account_identity(account)
    pinned = getattr(broker, "_pinned_account_identity", None)
    if pinned is not None and pinned != identity:
        return "偵測到券商帳戶漂移，已拒絕連線。請確認原始交易帳戶。"
    if not broker.settings.shioaji_simulation:
        if not all(identity) or identity[0] != kind:
            return "券商帳戶識別資料不完整或市場不符，實盤禁止連線。"
        if getattr(account, "signed", None) is not True:
            return "券商尚未確認帳戶完成簽署（signed=False），實盤禁止連線。"
        db = getattr(broker, "_ledger", None)
        if db is not None and not db.verify_live_account(broker.broker_type, account_digest(identity)):
            return "券商帳戶漂移或舊委託尚未核對帳戶，已停止連線並保留圈存。"
    return ""


def session_account_ok(broker, account, kind, sdk_attr):
    """An SDK may replace its default account or mutate an existing account in place."""
    if not broker._connected:
        return False
    if getattr(broker, "_pinned_account_identity", None) is None and not broker._require_branch():
        return True
    selected = getattr(broker._api, sdk_attr, None)
    if selected is not None and account_identity(account) != account_identity(selected):
        broker._connected = False
        broker._last_error = "偵測到券商帳戶漂移，已停止交易。"
        return False
    error = account_error(broker, account, kind)
    if not error and selected is not None:
        error = account_error(broker, selected, kind)
    if error:
        broker._connected = False
        broker._last_error = error
        return False
    return True


def overlay_halt(quote, halted):
    if quote is not None and halted:
        return quote.model_copy(update={"is_halted": True, "rth_session_ready": False})
    return quote


def _trade_day(status: Any, us: bool, order=None) -> tuple[str, bool]:
    zone = ET_TZ if us else TW_TZ
    days = set()
    for obj, key in ((status, "order_datetime"), (status, "trade_date"), (order, "trade_date"),
                     (status, "order_ts"), (status, "canonical_trade_date")):
        raw = getattr(obj, key, None)
        if raw is None or not str(raw).strip():
            continue
        try:
            value = str(raw).strip().replace("/", "-")
            if key == "order_datetime" and re.fullmatch(r"(?:\d{8}|\d{4}-\d{2}-\d{2})", value):
                days.add(date.fromisoformat(value).isoformat())
                continue
            if key == "order_ts" and re.fullmatch(r"[0-9]+(?:\.[0-9]+)?", value):
                ms = _parse_deal_ts_ms(int(Decimal(value)), us=us)
                if ms is None:
                    continue
                dt = _EPOCH + timedelta(milliseconds=ms)
            else:
                dt = datetime.fromisoformat(value.replace("Z", "+00:00"))
            if key == "order_datetime" and dt.tzinfo is None:
                dt = dt.replace(tzinfo=TW_TZ)
            days.add((dt.astimezone(zone) if dt.tzinfo else dt).date().isoformat())
        except (ValueError, InvalidOperation, OverflowError):
            continue  # One unusable field cannot contradict an independently valid date.
    return (next(iter(days)) if len(days) == 1 else ""), len(days) > 1


_ISO_DEAL_TS = re.compile(
    r"[0-9]{4}-[0-9]{2}-[0-9]{2}(?:[T ][0-9]{2}:[0-9]{2}(?::[0-9]{2}(?:[.,][0-9]{1,9})?)?"
    r"(?:Z|[+-][0-9]{2}(?::?[0-5][0-9])?)?)?"
)
_EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)


def _parse_deal_ts_ms(value, *, us: bool) -> int | None:
    """Parse wire integers without a float round trip. Only TW permits naive local times."""
    if isinstance(value, str):
        s = value.strip()
        if _ISO_DEAL_TS.fullmatch(s):
            try:
                dt = datetime.fromisoformat(s.replace("Z", "+00:00"))
                if dt.tzinfo is None:
                    if us:
                        return None
                    dt = dt.replace(tzinfo=TW_TZ)
                return (dt - _EPOCH) // timedelta(milliseconds=1)
            except (ValueError, OverflowError):
                return None
        if not re.fullmatch(r"[0-9]{1,19}", s):
            return None
        value = int(s)
    if type(value) is not int or value > 2**63 - 1:
        return None
    if value >= 10**18:
        return value // 10**6
    if value >= 10**15:
        return value // 1000
    if value >= 10**12:
        return value
    if 10**9 <= value <= 4_102_444_800:
        return value * 1000
    return None


def parse_execution(status: Any, *, order_id, symbol, action, quantity, limit, multiplier=1,
                    us=False, order=None, account=None, require_branch=False) -> BrokerOrderUpdate:
    """Normalize one SDK snapshot. Quantity, price coverage and notional are independent evidence."""
    raw = getattr(status, "status", "")
    name = str(getattr(raw, "value", raw) or "")
    raw_quantity = getattr(order, "quantity", None)
    raw_status_qty = getattr(status, "order_quantity", None)
    wire_qty = _number(raw_status_qty)
    if quantity is None:
        quantity = wire_qty * multiplier if wire_qty is not None else 0
    counts = [getattr(status, k, None) for k in ("deal_quantity", "cum_qty")]
    counts = [_number(q) for q in counts if q is not None]
    malformed = None in counts or len(set(counts)) > 1
    reported = (counts[0] if counts and counts[0] else Decimal(0)) * multiplier
    broker_avg = _number(getattr(status, "avg_price", None))
    rows = {}
    prices = []
    price_conflict = False
    anonymous = False
    candidates = {}
    wire_deals = getattr(status, "deals", None)
    for i, deal in enumerate(wire_deals or []):
        field = deal.get if isinstance(deal, dict) else lambda key: getattr(deal, key, None)
        qty = _number(field("quantity"))
        px = _number(field("price"))
        if not qty or (not us and qty != int(qty)):
            malformed = True
            continue
        if field("price") is not None and px is None:
            malformed = True
        qty *= multiplier
        if px:
            prices.append(px)
        # Zero is a real sequence. A price backfill can complete, but never replace, a proven row.
        seq, seqno = (str(v).strip() if v is not None else "" for v in (field("seq"), field("seqno")))
        if seq and seqno and seq != seqno:
            malformed = True
        key = seq or seqno
        ts = _parse_deal_ts_ms(field("ts"), us=us)
        if key and key in rows:
            old = rows[key]
            if (old.quantity != qty or (px and old.price and px != old.price)
                    or (ts is not None and old.ts_utc_ms is not None and ts != old.ts_utc_ms)):
                malformed = True
                price_conflict |= bool(px and old.price and px != old.price)
            elif (px and not old.price) or (ts is not None and old.ts_utc_ms is None):
                rows[key] = replace(old, price=px or old.price, ts_utc_ms=old.ts_utc_ms if old.ts_utc_ms is not None else ts)
            continue
        anonymous |= not key
        if not counts:
            for other_key, price, stamp in candidates.get(qty, ()):
                if ((not key or not other_key) and (not px or not price or px == price)
                        and (not ts or not stamp or ts == stamp)):
                    malformed = True
            candidates.setdefault(qty, []).append((key, px, ts))
        rows[key or i] = BrokerDeal(qty, px or Decimal(0), key, ts, i)

    observed = sum((d.quantity for d in rows.values()), Decimal(0))
    priced = sum((d.quantity for d in rows.values() if d.price), Decimal(0))
    # Never promote a duplicate sum into a durable fill floor. Released reservations require a clean poll.
    if counts and observed > reported:
        malformed = True
    executed = reported if counts and malformed else max(reported, observed)
    if malformed and anonymous and not counts:
        executed = Decimal(0)
    unpriced = observed > priced
    fractional = executed != int(executed)
    malformed |= executed > quantity or (multiplier != 1 and fractional)
    avg = value = gross = sdk_avg = None
    if not malformed and executed and priced == executed:
        with localcontext() as ctx:
            ctx.prec = 64
            total = sum(d.quantity * d.price for d in rows.values())
            mean = total / executed
            avg = mean.quantize(Decimal("1e-8"), rounding=ROUND_HALF_EVEN)
            if us:
                floor8 = mean.quantize(Decimal("1e-8"), rounding=ROUND_FLOOR)
                sdk_avg = floor8.quantize(Decimal("1e-6"), rounding=ROUND_HALF_UP)
            if broker_avg and (not reported or reported == executed) and broker_avg not in (avg, sdk_avg):
                price_conflict = True
            value = total.quantize(Decimal("0.0001"), rounding=ROUND_HALF_EVEN)
            gross = total.quantize(Decimal("0.01"), rounding=ROUND_HALF_EVEN)
    elif not malformed and executed and not unpriced and reported == executed and broker_avg:
        avg = broker_avg.quantize(Decimal("1e-8"))

    mapped = map_shioaji_status(name, executed, quantity)
    token = _status_token(name)
    partial = token in ("partfilled", "partiallyfilled")
    partial_without_fill = partial and not executed
    pending = not partial and map_shioaji_status(name, 0, 0) == "unknown"
    detail = "partial_without_fill" if partial_without_fill else "pending_submit" if token == "pendingsubmit" else ""
    message = str(getattr(status, "msg", "") or "")
    if _status_token(message) == token:
        message = ""
    if is_inactive_status(name) and mapped == "unknown":
        detail = ORDER_DETAIL_INACTIVE_PENDING
        message = "永豐委託尚未取得交易所確認，仍保留圈存。系統會繼續核對，請勿重複下單。"
    tentative = bool(executed and not avg)
    cancel_context = mapped in ("cancelled", "rejected")
    day, identity_conflict = _trade_day(status, us, order)
    identity = account_identity(getattr(order, "account", None))
    identity_conflict |= not owns_account(account, identity, "H" if us else "S", require_branch)
    price = _number(limit)
    identity_conflict |= price is None
    limit = float(price or 0)
    raw_cancel = getattr(status, "cancel_quantity", None)
    cancelled = _number(raw_cancel)
    if cancelled is not None:
        cancelled *= multiplier
    tif = getattr(order, "time_in_force", None) or getattr(order, "tif", None) or getattr(order, "order_type", "")
    # Only an explicit wire zero qualifies. A failed numeric conversion also looks like
    # zero in the legacy adapter, so inspect the SDK value before granting the exception.
    zero_deals = (_number(getattr(status, "deal_quantity", None)) == 0
                  or (isinstance(wire_deals, (list, tuple)) and not wire_deals))
    auto_cancel = (not us and _status_token(tif).rsplit(".", 1)[-1] in ("ioc", "fok")
                   and token in ("cancelled", "canceled") and wire_qty == 0 and zero_deals
                   and (raw_quantity is None or _number(raw_quantity) is not None)
                   and (raw_cancel is None or cancelled == 0) and executed == 0 and not malformed
                   and not observed and not broker_avg)
    cancel_mismatch = bool(
        (mapped == "cancelled" and not auto_cancel and (
            quantity <= 0 or cancelled is None or executed + cancelled != quantity
            or (not us and (cancelled % multiplier or executed % multiplier))))
        or (mapped == "rejected" and bool(executed or observed))
    )
    if cancel_mismatch:
        mapped = "unknown"
        message = "券商回報的成交與撤銷股數合計不符，仍保留圈存。系統會繼續核對，請查看券商委託明細。"
    # Retain dates even for unpriced deals omitted from the executable prefix.
    deal_days = set()
    for deal in rows.values():
        if deal.ts_utc_ms is not None:
            try:
                instant = _EPOCH + timedelta(milliseconds=deal.ts_utc_ms)
                deal_days.add(instant.astimezone(ET_TZ if us else TW_TZ).date().isoformat())
            except OverflowError:
                malformed = True
    identity_conflict |= (quantity <= 0 and not auto_cancel) or quantity != int(quantity) or quantity % multiplier != 0
    deal_conflict = malformed or (tentative and limit <= 0)
    conflict = deal_conflict or price_conflict
    price_working = (price_conflict and not (identity_conflict or deal_conflict or pending)
                     and token in ("submitted", "presubmitted", "working", "open", "partfilled", "partiallyfilled")
                     and 0 < executed < quantity)
    if conflict or identity_conflict:
        mapped = "unknown"
        avg = value = gross = sdk_avg = None
        if malformed:
            priced = Decimal(0)
        message = ("券商成交均價與逐筆明細不符，仍保留圈存。系統會重新核對，請先勿重複下單。"
                   if price_conflict else "券商委託或成交明細不一致，仍保留圈存。系統會繼續核對，請查看券商明細。")
    display = float(avg.quantize(Decimal("0.0001"), rounding=ROUND_HALF_EVEN)) if avg else None
    return BrokerOrderUpdate(
        broker_order_id=order_id, symbol=symbol, action=action, order_qty=int(quantity),
        filled_qty=int(executed), status=mapped, status_detail=detail, message=message,
        limit_price=round(limit, 4) if limit > 0 else None, deals_qty=int(priced),
        avg_fill_price=display if avg else (limit if tentative and not conflict and limit > 0 else None),
        exact_avg_fill_price=avg, exact_cum_value=value, exact_cum_gross=gross,
        raw_avg_fill_price=avg if not pending and mapped != "unknown" else None,
        deal_min_price=min(prices, default=None), deal_max_price=max(prices, default=None),
        has_fractional_fill=fractional, exact_filled_qty=float(executed) if fractional else None,
        unproven_working=pending or partial_without_fill or conflict or identity_conflict or cancel_mismatch,
        priced_filled_qty=priced, account_identity=identity, cancel_quantity=cancelled, tw_auto_cancel=auto_cancel,
        wire_order_quantity=wire_qty, zero_deals_confirmed=zero_deals,
        price_is_tentative=tentative, avg_price_is_fallback=tentative, unpriced_deals_present=unpriced,
        deal_conflict=deal_conflict, price_conflict=price_conflict, identity_conflict=identity_conflict,
        price_conflict_working=price_working,
        deal_market_dates=tuple(sorted(deal_days)),
        lot_multiplier=None if us else int(multiplier),
        deal_data_anomaly=malformed, trade_date_ymd=day, sdk_report=True, sdk_deal_avg=sdk_avg,
        unverified_cancel=cancel_context and (tentative or conflict or cancel_mismatch),
        cancel_evidence_conflict=cancel_mismatch and token in ("failed", "rejected"),
        deals=tuple(sorted(
            # A TW execution may have a known time before its price arrives.
            # unpriced_deals_present keeps these rows out of priced prefixes.
            (d for d in rows.values() if d.price or (not us and tentative)),
            key=lambda d: execution_key(d.ts_utc_ms or 0, d.seq, order_id, d.orig_idx),
        )),
    )


def stage_trade(previous, current, update: BrokerOrderUpdate) -> None:
    """Only two separate dated broker polls can corroborate a same-quantity change."""
    key = update.broker_order_id
    if update.trade_date_ymd and any(d != update.trade_date_ymd for d in update.deal_market_dates):
        update.deal_data_anomaly = update.deal_conflict = True
        update.status = "unknown"
        update.message = "成交時間與委託交易日不符，系統將重新核對券商明細。"
    if key in current:
        current[key].identity_conflict = True
        current[key].status = "unknown"
        return
    current[key] = update
    prior = previous.get(key)
    if not prior or not update.trade_date_ymd or prior.identity_conflict or update.identity_conflict:
        return
    if any(getattr(prior, k) != getattr(update, k) for k in (
        "account_identity", "trade_date_ymd", "symbol", "action", "order_qty", "filled_qty", "exact_filled_qty",
    )):
        return
    if prior.raw_avg_fill_price and update.raw_avg_fill_price:
        if ((prior.sdk_deal_avg is None and update.sdk_deal_avg == prior.raw_avg_fill_price)
                or (update.sdk_deal_avg is None and prior.sdk_deal_avg == update.raw_avg_fill_price)):
            return  # Broker six-place average and its full deal list are compatible, not two exact polls.
        if prior.raw_avg_fill_price == update.raw_avg_fill_price and all(
            a is None or b is None or a == b for a, b in (
                (prior.exact_cum_value, update.exact_cum_value), (prior.exact_cum_gross, update.exact_cum_gross)
            )
        ):
            update.price_corroborated = True
        else:
            update.price_conflict_working = (
                update.status in ("submitted", "partially_filled") and not update.unproven_working
                and 0 < update.filled_qty < update.order_qty
            )
            update.price_conflict = True
            update.message = "券商兩次回報的成交價不同，仍保留圈存。系統會重新核對，請先勿重複下單。"
            update.status = "unknown"


def cancel_target_matches(broker, trade, current, verify):
    """Re-read the exact SDK object, even for callers without an engine verifier."""
    if trade is None:
        return False
    try:
        raw = broker._parse_trade_to_update(trade)
    except Exception:
        return False
    if (not raw or raw.identity_conflict or raw.unverified_cancel
            or raw.status in ("filled", "cancelled", "rejected")
            or any(getattr(current, key) != getattr(raw, key) for key in (
                "broker_order_id", "account_identity", "trade_date_ymd", "symbol", "action", "order_qty"))):
        return False
    if verify and not verify(raw):
        return False
    return (account_identity(getattr(trade.order, "account", None)) == current.account_identity
            and broker.owns_trade_account(current.account_identity))


def stage_snapshots(broker, trades):
    """Stage each date independently. The legacy ID lookup exposes the newest dated trade."""
    previous = getattr(broker, "_dated_trade_updates", {})
    staged = {}
    raw = {}
    owned_trades = []
    for trade in trades:
        try:
            identity = account_identity(getattr(getattr(trade, "order", None), "account", None))
            if not broker.owns_trade_account(identity):
                continue
            update = broker._parse_trade_to_update(trade)
            if update is None:
                continue
            day = update.trade_date_ymd
            stage_trade(previous.get(day, {}), staged.setdefault(day, {}), update)
            raw[day, update.broker_order_id] = trade
            owned_trades.append(trade)
        except Exception:
            # Never log the SDK object or exception text, which may contain account data.
            logging.getLogger(__name__).warning("券商單筆委託格式異常，已隔離並等待下次同步。")
    latest = {}
    active = {}
    for day in sorted(staged):
        for oid, update in staged[day].items():
            if oid in latest and not latest[oid].trade_date_ymd:
                update.identity_conflict = True
            latest[oid] = update
            if update.status in ("filled", "cancelled", "rejected") or update.identity_conflict:
                active.pop(oid, None)
            else:
                active[oid] = raw[day, oid]
    broker._dated_trade_updates = staged
    broker._cached_trade_updates = latest
    broker._active_trades = active
    return owned_trades


def balance_fetch_ok(raw_bal: Any) -> tuple[bool, str]:
    """(ok, raw_status). A missing/empty `status` is tolerated (legacy objects); any present non-`Fetched` is not."""
    if isinstance(raw_bal, dict):
        st = raw_bal.get("status")
    else:
        try:
            st = getattr(raw_bal, "status", None)
        except Exception:
            return False, "status_unreadable"
    if st is None:
        return True, ""
    raw = str(getattr(st, "value", st) or "").strip()
    if not raw:
        return True, ""
    norm = raw.rsplit(".", 1)[-1].lower()
    return norm == "fetched", raw


def _exc_names(exc: BaseException) -> set[str]:
    return {c.__name__ for c in type(exc).__mro__}


RATE_LIMIT_EXC_NAMES = ("RateLimitError", "TooManyRequestsError", "MarketDataQueryUsageLimitError")


def _explicit_http_429(exc: BaseException) -> bool:
    """Only a structured status code counts — never a "429" appearing somewhere in free text (an order id, a
    timestamp, a timeout message, ...): a misread "not sent" on a placed order would cause a duplicate order."""
    for attr in ("status_code", "http_status"):
        try:
            val = getattr(exc, attr, None)
        except Exception:
            val = None
        if isinstance(val, int) and not isinstance(val, bool) and val == 429:
            return True
    return False


def classify_place_order_exception(sj: Any, exc: BaseException) -> str:
    """-> 'system_maintenance' | 'ca_expired' | 'outcome_unknown' | 'rate_limited' | 'auth' | 'definite' | 'ambiguous'.

    "Definitely not sent" kinds come ONLY from exact exception classes (`SystemMaintenance`, `CaExpiredError`,
    `RateLimitError`, `AccountNotSignError`, ...) or an explicit `status_code == 429`. Message text is never parsed:
    a timeout whose text merely contains digits like "429" stays `ambiguous` (locked as unknown, never re-sent)."""
    names = _exc_names(exc)

    def _is(name: str) -> bool:
        cls = getattr(sj, name, None) if sj is not None else None
        if isinstance(cls, type) and issubclass(cls, BaseException) and isinstance(exc, cls):
            return True
        return name in names

    if _is("OrderOutcomeUnknownError"):
        return "outcome_unknown"
    if _is("SystemMaintenance"):
        return "system_maintenance"
    if _is("CaExpiredError"):
        return "ca_expired"
    if any(_is(n) for n in RATE_LIMIT_EXC_NAMES) or _explicit_http_429(exc):
        return "rate_limited"
    if _is("AuthError") or _is("TokenError"):
        return "auth"
    for name in (
        "ShioajiValueError", "ShioajiTypeError", "AccountNotProvideError", "CaError",
        "AccountNotSignError", "BadRequestError", "ValidationError",
    ):
        if _is(name):
            return "definite"
    return "ambiguous"


ERROR_CODE_FOR_KIND = {
    "system_maintenance": BROKER_ERROR_SYSTEM_MAINTENANCE,
    "ca_expired": BROKER_ERROR_CA_EXPIRED,
    "rate_limited": BROKER_ERROR_RATE_LIMITED,
    "outcome_unknown": BROKER_ERROR_OUTCOME_UNKNOWN,
}


def read_ca_expiry(api: Any, person_ids: list[str]) -> Optional[datetime]:
    """Safely call `api.get_ca_expiretime(person_id)` (absent on mocks / older SDKs -> None)."""
    fn = getattr(api, "get_ca_expiretime", None)
    if not callable(fn):
        return None
    for pid in [p for p in person_ids if p] or [""]:
        try:
            raw = fn(pid) if pid else fn()
        except TypeError:
            continue
        except Exception:
            continue
        dt = _coerce_dt(raw)
        if dt is not None:
            return dt
    return None


def _coerce_dt(raw: Any) -> Optional[datetime]:
    if raw is None:
        return None
    if isinstance(raw, datetime):
        dt = raw
    elif isinstance(raw, date):
        dt = datetime(raw.year, raw.month, raw.day)
    else:
        try:
            dt = datetime.fromisoformat(str(raw).strip().replace("/", "-").replace("Z", "+00:00"))
        except Exception:
            return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=TW_TZ)
    return dt.astimezone(timezone.utc)


def ca_status_fields(expire_at: Optional[datetime], expired_flag: bool) -> dict[str, Any]:
    if expire_at is None:
        return {"ca_expire_at": None, "ca_days_left": None, "ca_expiry_warning": bool(expired_flag), "ca_expired": bool(expired_flag)}
    secs = (expire_at - datetime.now(timezone.utc)).total_seconds()
    days_left = int(math.floor(secs / 86400.0))
    expired = bool(expired_flag or secs <= 0)
    return {
        "ca_expire_at": expire_at.astimezone(TW_TZ).date().isoformat(),
        "ca_days_left": days_left,
        "ca_expiry_warning": expired or days_left <= CA_EXPIRY_WARNING_DAYS,
        "ca_expired": expired,
    }


def inspect_cancel_response(resp: Any) -> tuple[Optional[bool], str]:
    """Look at the Trade returned by `api.cancel_order` so a failed cancel is never reported as success.
    -> (True confirmed cancelled | False failed | None undetermined, message)."""
    if resp is None or isinstance(resp, (bool, int, str)):
        if resp is False:
            return False, "券商回傳撤單失敗"
        return None, ""
    st_obj = getattr(resp, "status", None)
    st_val = getattr(st_obj, "status", None)
    st_val = getattr(st_val, "value", st_val)
    raw = st_val.lower() if isinstance(st_val, str) else ""
    msg_val = getattr(st_obj, "msg", "")
    msg = msg_val.strip() if isinstance(msg_val, str) else ""
    if "cancel" in raw:
        return True, msg
    if "fail" in raw or "reject" in raw:
        return False, msg or "券商回報撤單失敗"
    low = msg.lower()
    if msg and any(k in low for k in ("失敗", "無法", "不可", "fail", "error", "reject")) and "cancel" not in raw:
        return False, msg
    return None, msg
