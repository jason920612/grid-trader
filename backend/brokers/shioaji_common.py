"""Shioaji v1.8.0 pitfalls shared by the TW (S) and US (H) adapters.

- `OrderStatus.Inactive` = non-blocking placement not yet acknowledged -> "unknown" (NEVER "cancelled").
- `AccountBalance.status` is a `FetchStatus`; `Unfetch`/`Fetching` carry a placeholder 0 balance -> unavailable.
- Named exceptions: `SystemMaintenance` (HTTP 503, definitely not sent -> retryable), `CaExpiredError` (CA expired),
  `OrderOutcomeUnknownError` (HTTP 409, may exist upstream -> unknown / reconcile, never resend).
"""

from __future__ import annotations

import math
from datetime import date, datetime, timezone
from decimal import Decimal
from typing import Any, Optional

from ..engine.market_hours import TW_TZ
from .base import (
    BROKER_ERROR_CA_EXPIRED,
    BROKER_ERROR_OUTCOME_UNKNOWN,
    BROKER_ERROR_RATE_LIMITED,
    BROKER_ERROR_SYSTEM_MAINTENANCE,
)

CA_EXPIRY_WARNING_DAYS = 30
SYSTEM_MAINTENANCE_BLOCK_SEC = 60.0


def map_shioaji_status(raw_status: str, filled_qty: Decimal | int, order_qty: Decimal | int) -> str:
    s = (raw_status or "").strip().lower()
    if "." in s:
        s = s.rsplit(".", 1)[-1]  # "status.inactive" -> "inactive"
    if "filled" in s and "part" not in s:
        return "filled"
    if "part" in s:
        return "partially_filled"
    if "inactive" in s:
        # P0-1: never "cancelled" — releasing the reservation here would allow a duplicate order
        return "partially_filled" if filled_qty > 0 else "unknown"
    if "cancel" in s or "expire" in s:
        return "cancelled"
    if "fail" in s or "reject" in s:
        return "rejected"
    if order_qty > 0 and filled_qty >= order_qty:
        return "filled"
    if filled_qty > 0:
        return "partially_filled"
    return "submitted"


def is_inactive_status(raw_status: str) -> bool:
    return "inactive" in (raw_status or "").strip().lower()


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
