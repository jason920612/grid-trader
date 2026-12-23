#!/usr/bin/env python3
"""GridTrader broker sidecar (route C): ultra-thin Shioaji <-> NDJSON JSON-RPC 2.0 bridge.

One process per tier (``--tier live`` and ``--tier sim`` are separate processes); the C++ backend spawns it,
writes a one-time token as the first stdin line, reads one ``ready`` JSON line from stdout, connects to the
announced Unix socket (Linux, mode 0600) or 127.0.0.1 TCP port (Windows) and speaks the protocol described in
broker_sidecar/protocol.md.  stdin EOF (parent died / closed the pipe) logs every session out and exits.

Deliberately stdlib-only and tiny: socket json threading queue sys os hashlib gc time signal.  The Shioaji SDK
itself is imported lazily on the first ``session.open`` so the transport works (and is testable) without it.
"""
import gc
import hashlib
import json
import os
import queue
import signal
import socket
import sys
import threading
import time

PROTOCOL_VERSION = "1.1"  # 1.1 (M3, additive): US 複委託 account/region selectors, evt.halt, true-UTC Snapshot.ts
SIDECAR_VERSION = "0.4.1-m3"
# M3 red-team P1-2: one line cap for BOTH directions, announced in sys.hello `max_line_bytes` (the C++ client adopts
# it, clamped to [64 KiB, 32 MiB]).  A reply / event that would exceed it is NEVER written (the client would have to
# drop the line): a reply becomes an INTERNAL_ERROR reply, an event is dropped and counted.
MAX_LINE_BYTES = 16 << 20
TICK_QUEUE_HIGH_WATERMARK = 50000
HELLO_TIMEOUT_S = 5.0
MAX_AUTH_ATTEMPTS = 3
LOGOUT_TIMEOUT_S = 5.0

# JSON-RPC 2.0 standard errors
PARSE_ERROR = -32700
INVALID_REQUEST = -32600
METHOD_NOT_FOUND = -32601
INVALID_PARAMS = -32602
INTERNAL_ERROR = -32603
# Sidecar / SDK errors (server error range)
SDK_ERROR = -32000
UNAUTHORIZED = -32001
HELLO_REQUIRED = -32002
SHUTTING_DOWN = -32003
SDK_UNAVAILABLE = -32004
SDK_TIMEOUT = -32005
TIER_MISMATCH = -32010
SESSION_NOT_FOUND = -32011
SESSION_LIMIT = -32012
CA_ACTIVATION_FAILED = -32013
CONTRACT_NOT_FOUND = -32020
ORDER_NOT_FOUND = -32021
ACCOUNT_NOT_FOUND = -32022
QUEUE_EXPIRED = -32025
KILL_SWITCH = -32026
FAULT_INJECTED = -32040

EVENTS = ("evt.tick", "evt.bidask", "evt.order", "evt.trades", "evt.session", "evt.halt", "evt.log")

ACTIONS = ("Buy", "Sell")
PRICE_TYPES = ("LMT", "MKT")  # stocks: limit or market only (MKP = futures range-market, never a stock order)
TIME_IN_FORCE = ("ROD", "IOC", "FOK")
ORDER_LOTS = ("Common", "Odd", "IntradayOdd", "Fixing")
ORDER_CONDS = ("Cash", "MarginTrading", "ShortSelling")
QUOTE_TYPES = ("tick", "bidask")
UNITS = ("Common", "Share")
# Protocol 1.1 (M3): US 複委託 (sub-brokerage, account type H).  `account` selects the SDK account object every
# account-scoped call runs against ("stock" = api.stock_account, the default; "us" = the H account); `region`
# selects the contract namespace ("TW" default, "US" = contracts.get(code, region="US")).
REGIONS = ("TW", "US")
US_TIME_IN_FORCE = ("DAY", "ATC")  # 複委託 day order / closing-auction (business rules: C++ ShioajiUSBroker)
MAX_US_SHARES_PER_ORDER = 1000000  # whole shares only (no lots, no fractional shares)

# Last line of defence against a lots/shares unit mix-up (red-team P1-5): `Common` / `Fixing` quantities are LOTS
# (1 lot = 1,000 shares), `Odd` / `IntradayOdd` quantities are SHARES.  Anything above these caps is refused with
# INVALID_PARAMS before the SDK is ever touched (a 999-share odd-lot intent can never become a 999-lot order).
LOT_UNIT_ORDER_LOTS = ("Common", "Fixing")
SHARE_UNIT_ORDER_LOTS = ("Odd", "IntradayOdd")
MAX_LOTS_PER_ORDER = 499
MAX_ODD_SHARES_PER_ORDER = 999

# Shioaji SDK datetimes are naive Asia/Taipei wall time; on the wire every datetime carries an explicit offset
# (red-team P1-3) so the C++ side never has to guess (it parses with NaiveTz::RejectNaive).
SDK_NAIVE_TZ_SUFFIX = "+08:00"

# M2 red-team P1-4: Shioaji TW `Snapshot.ts` is Taipei WALL-CLOCK time encoded as if it were a UTC epoch.  Every
# epoch on the wire is TRUE UTC, always in nanoseconds: the sidecar subtracts 8 h exactly like
# backend/brokers/shioaji_tw.py `_parse_tw_snapshot_ts` (ns; ms / s magnitudes tolerated the same way).
TAIPEI_UTC_OFFSET_NS = 8 * 3600 * 1000000000


def snapshot_ts_to_utc_ns(raw):
    """Naive-Taipei `Snapshot.ts` -> true UTC epoch nanoseconds (None when absent / not a positive integer)."""
    if isinstance(raw, bool):
        return None
    if isinstance(raw, str) and raw.isascii() and raw.isdigit():
        raw = int(raw)
    if not isinstance(raw, int) or raw <= 0:
        return None
    if raw > 10 ** 15:
        ns = raw
    elif raw > 10 ** 12:
        ns = raw * 1000000
    else:
        ns = raw * 1000000000
    return ns - TAIPEI_UTC_OFFSET_NS


def snapshots_to_wire(snaps):
    """to_wire(snapshots) with every `ts` rewritten to true UTC ns (P1-4)."""
    out = []
    for snap in to_wire(list(snaps or [])):
        if isinstance(snap, dict) and "ts" in snap:
            snap["ts"] = snapshot_ts_to_utc_ns(snap["ts"])
        out.append(snap)
    return out

NO_REPLY = object()  # handler result: send nothing (used by the fake to simulate a hung SDK call)
_STOP = object()


class RpcError(Exception):
    def __init__(self, code, message, data=None):
        Exception.__init__(self, message)
        self.code = code
        self.message = message
        self.data = data


# --------------------------------------------------------------------------------------------- wire helpers
MAX_WIRE_DEPTH = 16
MAX_DECIMAL_EXPONENT = 400  # |adjusted exponent| bound: keeps a hostile Decimal('1E+999999999') from exploding


def plain_decimal(text):
    """Normalise a decimal / float repr into the wire form ``-?\\d+(\\.\\d*[1-9])?``.

    Accepts plain or scientific notation ('612.50', '1.5e-07', '1E+3', '-0.0'); never emits an exponent,
    a '+' sign, leading zeros, trailing fractional zeros or '-0'.  Returns None for anything that is not a
    finite decimal number (NaN / Inf / garbage), so the C++ fixed-point parser can always consume the result.
    """
    s = str(text).strip().lower()
    if not s:
        return None
    sign = ""
    if s[0] in "+-":
        sign, s = ("-" if s[0] == "-" else ""), s[1:]
    mant, has_e, exp_txt = s.partition("e")
    if has_e:
        if exp_txt[:1] in "+-":
            exp_digits = exp_txt[1:]
        else:
            exp_digits = exp_txt
        if not exp_digits or not exp_digits.isdigit() or not exp_digits.isascii() or len(exp_digits) > 6:
            return None
        exp = int(exp_txt)
    else:
        exp = 0
    whole, dot, frac = mant.partition(".")
    if (whole and not (whole.isdigit() and whole.isascii())) or (frac and not (frac.isdigit() and frac.isascii())):
        return None
    if not whole and not frac:
        return None
    digits = whole + frac
    point = len(whole) + exp  # number of digits left of the decimal point
    if abs(point) > MAX_DECIMAL_EXPONENT + 64:
        return None
    if point <= 0:
        int_part, frac_part = "0", "0" * (-point) + digits
    elif point >= len(digits):
        int_part, frac_part = digits + "0" * (point - len(digits)), ""
    else:
        int_part, frac_part = digits[:point], digits[point:]
    int_part = int_part.lstrip("0") or "0"
    frac_part = frac_part.rstrip("0")
    if int_part == "0" and not frac_part:
        return "0"  # never "-0"
    return sign + int_part + ("." + frac_part if frac_part else "")


def _decimal_to_wire(obj):
    """Duck-typed decimal.Decimal (no `decimal` import): finite -> plain fixed-point string, NaN/Inf -> None."""
    is_finite = getattr(obj, "is_finite", None)
    if callable(is_finite) and not is_finite():
        return None
    adjusted = getattr(obj, "adjusted", None)
    if callable(adjusted) and abs(adjusted()) > MAX_DECIMAL_EXPONENT:
        return None
    try:
        return plain_decimal(format(obj, "f"))
    except (TypeError, ValueError):
        return plain_decimal(str(obj))


def _float_to_wire(x):
    if x != x or x in (float("inf"), float("-inf")):
        return None  # NaN / Inf never travel as numbers (C++ rejects JSON floats, and these are not decimals)
    return plain_decimal(repr(x))  # shortest round-trip repr, exponent expanded: 1e-05 -> "0.00001"


def _is_sequence_like(obj):
    """Generic iterable *sequence* (e.g. Shioaji's DealsView): __iter__ + __len__, not a string/bytes/mapping."""
    if isinstance(obj, (str, bytes, bytearray, dict, set, frozenset)) or callable(getattr(obj, "keys", None)):
        return False
    return callable(getattr(obj, "__iter__", None)) and callable(getattr(obj, "__len__", None))


US_NAIVE_TZ_SUFFIX = "+00:00"  # Shioaji US (複委託) tick datetimes are naive UTC (backend shioaji_us.py L611-612)


def _iso_with_zone(obj, text, naive_suffix=SDK_NAIVE_TZ_SUFFIX):
    """isoformat() of a date/time-like object.  A naive *datetime* gets the explicit offset of its source (Shioaji
    TW: Taipei wall time "+08:00"; US ticks: UTC "+00:00"); an aware datetime keeps its own offset; plain dates
    and times are unchanged."""
    utcoffset = getattr(obj, "utcoffset", None)
    if not (callable(utcoffset) and callable(getattr(obj, "date", None)) and hasattr(obj, "tzinfo")):
        return text  # datetime.date / datetime.time / other isoformat() objects
    try:
        offset = utcoffset()
    except Exception:
        offset = None
    return text + naive_suffix if offset is None else text


def simtrade_flag(quote):
    """The required top-level `simtrade` boolean of evt.tick / evt.bidask (red-team P1-3), or None when the SDK
    object does not carry a usable flag (the event is then dropped: never silently assumed to be a real trade)."""
    v = getattr(quote, "simtrade", None)
    if isinstance(v, bool):
        return v
    if isinstance(v, int) and v in (0, 1):
        return bool(v)
    return None


def _public_attrs(obj):
    """Public data attributes of objects without a usable __dict__ (__slots__ / native pyo3 getters)."""
    out = {}
    for name in dir(obj):
        if name.startswith("_"):
            continue
        try:
            value = getattr(obj, name)
        except Exception as exc:
            _raise_if_session_invalid(exc)
            continue
        if callable(value):
            continue
        out[name] = value
    return out


def to_wire(obj, _depth=0, naive_suffix=SDK_NAIVE_TZ_SUFFIX):
    """Convert SDK objects to JSON-safe values.

    Integers stay integers; every other number (float, Decimal) becomes a plain fixed-point decimal string with
    no exponent ("612.5", "0.00001") or null when it is not finite.  Containers, mappings, generic sequences
    (DealsView), enums (-> raw value), pydantic-style models (model_dump / dict / to_dict) and plain objects
    (public attributes) are converted recursively.  Naive datetimes get `naive_suffix` (default Taipei "+08:00").
    """
    if _depth > MAX_WIRE_DEPTH:
        return str(obj)
    # Exact primitive type checks first: Shioaji 1.8.0 PyO3 enums (AccountType, Currency, TickType, Action, ...)
    # report isinstance(x, str) == True while NOT inheriting CPython str (json.dumps raises TypeError!).
    t = type(obj)
    if obj is None or t is bool or t is str:
        return obj
    if t is int:
        return obj
    if t is float:
        return _float_to_wire(obj)
    if t.__name__ == "Decimal":  # no `decimal` import: duck-typed by class name
        return _decimal_to_wire(obj)
    if isinstance(obj, (bytes, bytearray)):
        return obj.hex()

    def sub(v):
        return to_wire(v, _depth + 1, naive_suffix)

    if isinstance(obj, dict):
        return dict((str(k), sub(v)) for k, v in obj.items())
    if isinstance(obj, (list, tuple, set, frozenset)):
        return [sub(v) for v in obj]
    iso = getattr(obj, "isoformat", None)
    if callable(iso):
        return _iso_with_zone(obj, iso(), naive_suffix)
    keys = getattr(obj, "keys", None)
    value = getattr(obj, "value", None)
    if not callable(keys) and isinstance(value, (str, int)) and not isinstance(value, bool):
        return str(value) if isinstance(value, str) else int(value)  # SDK / stdlib / PyO3 enums -> pure primitive
    if isinstance(obj, bool):
        return bool(obj)
    if isinstance(obj, int):
        return int(obj)
    if isinstance(obj, float):
        return _float_to_wire(float(obj))
    if isinstance(obj, str):
        return str(obj)
    for name in ("model_dump", "dict", "to_dict"):
        fn = getattr(obj, name, None)
        if callable(fn):
            try:
                return sub(fn())
            except Exception as exc:
                _raise_if_session_invalid(exc)
    if callable(keys):
        try:
            return dict((str(k), sub(obj[k])) for k in keys())
        except Exception as exc:
            _raise_if_session_invalid(exc)
    if _is_sequence_like(obj):
        try:
            return [sub(v) for v in obj]
        except Exception as exc:
            _raise_if_session_invalid(exc)
    try:
        attrs = vars(obj)
    except TypeError:
        attrs = _public_attrs(obj)
        if not attrs:
            return str(obj)
    return dict((k, sub(v)) for k, v in attrs.items() if not str(k).startswith("_"))


def encode_line(obj):
    return (json.dumps(obj, separators=(",", ":"), ensure_ascii=True, allow_nan=False) + "\n").encode("ascii")


def session_id_for(api_key, simulation):
    """sha256(utf8(api_key) || "|" || ("1" if simulation else "0")) as lowercase hex."""
    return hashlib.sha256(api_key.encode("utf-8") + b"|" + (b"1" if simulation else b"0")).hexdigest()


def constant_time_equal(a, b):
    da = hashlib.sha256(a.encode("utf-8")).digest()
    db = hashlib.sha256(b.encode("utf-8")).digest()
    diff = 0
    for x, y in zip(da, db):
        diff |= x ^ y
    return diff == 0


def is_decimal_string(text, allow_zero=True):
    if not isinstance(text, str) or not text or len(text) > 32:
        return False
    whole, dot, frac = text.partition(".")
    if not whole or not whole.isdigit() or not whole.isascii():
        return False
    if dot and (not frac or not frac.isdigit() or not frac.isascii()):
        return False
    if not allow_zero and not any(c not in "0." for c in text):
        return False
    return True


# ------------------------------------------------------------------------------------------- param helpers
def p_str(params, name, required=True, max_len=256, choices=None, default=None):
    v = params.get(name, None)
    if v is None:
        if required:
            raise RpcError(INVALID_PARAMS, "missing string param '%s'" % name)
        return default
    if not isinstance(v, str) or not v or len(v) > max_len:
        raise RpcError(INVALID_PARAMS, "param '%s' must be a non-empty string (<= %d chars)" % (name, max_len))
    if choices is not None and v not in choices:
        raise RpcError(INVALID_PARAMS, "param '%s' must be one of %s" % (name, list(choices)))
    return v


def p_int(params, name, required=True, minimum=None, maximum=None, default=None):
    v = params.get(name, None)
    if v is None:
        if required:
            raise RpcError(INVALID_PARAMS, "missing integer param '%s'" % name)
        return default
    if isinstance(v, bool) or not isinstance(v, int):
        raise RpcError(INVALID_PARAMS, "param '%s' must be an integer" % name)
    if (minimum is not None and v < minimum) or (maximum is not None and v > maximum):
        raise RpcError(INVALID_PARAMS, "param '%s' out of range [%s, %s]" % (name, minimum, maximum))
    return v


def p_bool(params, name, default=False):
    v = params.get(name, default)
    if not isinstance(v, bool):
        raise RpcError(INVALID_PARAMS, "param '%s' must be a boolean" % name)
    return v


def p_decimal(params, name, required=True, allow_zero=True):
    v = params.get(name, None)
    if v is None and not required:
        return None
    if not is_decimal_string(v, allow_zero=allow_zero):
        raise RpcError(INVALID_PARAMS, "param '%s' must be a decimal string such as \"612.5\" (JSON floats are "
                                       "not accepted)" % name)
    return v


def p_codes(params, name="codes", max_items=500):
    v = params.get(name, None)
    if not isinstance(v, list) or not v or len(v) > max_items or not all(isinstance(c, str) and c for c in v):
        raise RpcError(INVALID_PARAMS, "param '%s' must be a non-empty list of codes (<= %d)" % (name, max_items))
    return v


def validate_order_params(params):
    """Protocol-level order validation shared by the real and the fake broker (business rules live in C++).

    `price_type`, `time_in_force`, `order_lot` and `order_cond` are REQUIRED: the sidecar never picks a silent
    default for anything that changes what reaches the exchange (e.g. a whole-lot `Common` order for a 50-share
    odd-lot intent).  Stock price types are LMT / MKT only (MKP is rejected explicitly)."""
    if params.get("price_type") == "MKP":
        raise RpcError(INVALID_PARAMS, "param 'price_type' MKP is not a stock price type (use LMT or MKT)")
    price_type = p_str(params, "price_type", choices=PRICE_TYPES)
    order = {
        "code": p_str(params, "code", max_len=16),
        "action": p_str(params, "action", choices=ACTIONS),
        "price_type": price_type,
        "time_in_force": p_str(params, "time_in_force", choices=TIME_IN_FORCE),
        "order_lot": p_str(params, "order_lot", choices=ORDER_LOTS),
        "order_cond": p_str(params, "order_cond", choices=ORDER_CONDS),
        "price": p_decimal(params, "price", allow_zero=(price_type == "MKT")),
        "quantity": p_int(params, "quantity", minimum=1, maximum=999999),
        "daytrade_short": p_bool(params, "daytrade_short", False),
        "custom_field": p_str(params, "custom_field", required=False, max_len=6),
        "timeout_ms": p_int(params, "timeout_ms", required=False, minimum=1, maximum=120000, default=30000),
    }
    cf = order["custom_field"]
    if cf is not None and not (cf.isascii() and cf.isalnum()):
        raise RpcError(INVALID_PARAMS, "param 'custom_field' must be 1..6 ASCII letters/digits")
    qty, lot = order["quantity"], order["order_lot"]
    if lot in LOT_UNIT_ORDER_LOTS and qty > MAX_LOTS_PER_ORDER:
        raise RpcError(INVALID_PARAMS, "param 'quantity' %d exceeds %d lots for order_lot %s (Common/Fixing "
                                       "quantities are LOTS of 1,000 shares)" % (qty, MAX_LOTS_PER_ORDER, lot))
    if lot in SHARE_UNIT_ORDER_LOTS and qty > MAX_ODD_SHARES_PER_ORDER:
        raise RpcError(INVALID_PARAMS, "param 'quantity' %d exceeds %d shares for order_lot %s (odd-lot "
                                       "quantities are SHARES)" % (qty, MAX_ODD_SHARES_PER_ORDER, lot))
    return order


def p_account(params):
    kind = canonical_account_type(p_str(params, "account", required=False, default="stock"))
    if kind not in ("S", "H"):
        raise RpcError(INVALID_PARAMS, "unknown account type")
    return "us" if kind == "H" else "stock"


def p_region(params):
    return p_str(params, "region", required=False, choices=REGIONS, default="TW")


def validate_us_order_params(params):
    """Protocol 1.1 `order.place{account:"us"}` (US 複委託): whole SHARES (1..1,000,000), TIF DAY/ATC, no TW-only
    fields - `order_lot` / `order_cond` / `daytrade_short` / `custom_field` are refused (Shioaji 1.8.0 raises
    ValueError on `custom_field` for US orders)."""
    for name in ("order_lot", "order_cond", "daytrade_short", "custom_field"):
        if params.get(name) is not None:
            raise RpcError(INVALID_PARAMS, "param '%s' is not valid for a US (account \"us\") order" % name)
    if params.get("price_type") == "MKP":
        raise RpcError(INVALID_PARAMS, "param 'price_type' MKP is not a stock price type (use LMT or MKT)")
    price_type = p_str(params, "price_type", choices=PRICE_TYPES)
    action = p_str(params, "action", choices=ACTIONS)
    if action == "Buy" and price_type == "MKT":
        raise RpcError(INVALID_PARAMS, "SinoPac US sub-brokerage does not support Buy MKT orders; use LMT")
    order = {
        "code": p_str(params, "code", max_len=16),
        "action": action,
        "price_type": price_type,
        "time_in_force": p_str(params, "time_in_force", choices=US_TIME_IN_FORCE),
        "price": p_decimal(params, "price", allow_zero=(price_type == "MKT")),
        "quantity": p_int(params, "quantity", minimum=1, maximum=MAX_US_SHARES_PER_ORDER),
        "custom_field": None,
        "timeout_ms": p_int(params, "timeout_ms", required=False, minimum=1, maximum=120000, default=30000),
    }
    return order


def canonical_account_type(raw):
    value = getattr(raw, "value", raw)
    s = str(value or "").strip().upper()
    if s.startswith("ACCOUNTTYPE."):
        s = s[len("ACCOUNTTYPE."):]
    if s in ("H", "INTL", "SUBBROKERAGE", "US"):
        return "H"
    if s in ("S", "STOCK", "TW"):
        return "S"
    return s


def _canonical_acct_type(acct):
    raw = acct.get("account_type") if isinstance(acct, dict) else getattr(acct, "account_type", None)
    return canonical_account_type(raw)


def _find_account(preferred, accounts, kind):
    if _canonical_acct_type(preferred) == kind:
        return preferred
    matches = [a for a in (accounts or []) if _canonical_acct_type(a) == kind]
    return next((a for a in matches if _field_of(a, "signed") is True), matches[0] if matches else None)


def find_us_account(api, accounts):
    return _find_account(getattr(api, "us_account", None), accounts, "H")


def _account_wire(obj, expected_type=None):
    row = to_wire(obj)
    if isinstance(row, dict) and row.get("account_type") is not None:
        kind = canonical_account_type(row["account_type"])
        if expected_type and kind and kind != expected_type:
            raise RpcError(ACCOUNT_NOT_FOUND, "broker returned another account type")
        row["account_type"] = kind
    return row


MAX_EXC_MRO = 16
MUTATION_METHODS = ("order.place", "order.cancel", "stock.reserve")
KILL_GATED_METHODS = ("order.place", "stock.reserve")
# Mutation errors default to `outcome_unknown: true` (red-team P1-2): the request may have reached the exchange.
# `false` ONLY for exception classes that prove the request was never sent - the same "definitely not sent" set
# backend/brokers/shioaji_common.classify_place_order_exception uses (maintenance, CA, rate limit, auth, local
# validation) - or a structured HTTP status 429.  OrderOutcomeUnknownError (HTTP 409) is ALWAYS unknown.
# M2 red-team P1-3: a bare class NAME is not proof.  The matching class must also be DEFINED BY THE SHIOAJI SDK
# (`cls.__module__` starts with "shioaji"): e.g. pydantic's `ValidationError` (pydantic_core) raised while the SDK
# was building / sending the order, or any third-party "TokenError", stays outcome_unknown:true.
SDK_MODULE_PREFIX = "shioaji"
OUTCOME_UNKNOWN_EXC_NAMES = ("OrderOutcomeUnknownError",)
NOT_SENT_EXC_NAMES = (
    "SystemMaintenance", "CaError", "CaExpiredError", "AccountNotSignError", "AccountNotProvideError",
    "RateLimitError", "TooManyRequestsError", "MarketDataQueryUsageLimitError",
    "ShioajiValueError", "ShioajiTypeError", "BadRequestError", "ValidationError",
)
# Sidecar-side RPC errors of a mutation raised BEFORE any SDK call: provably not sent.
NOT_SENT_RPC_CODES = (INVALID_PARAMS, SESSION_NOT_FOUND, CONTRACT_NOT_FOUND, ORDER_NOT_FOUND, ACCOUNT_NOT_FOUND,
                      SDK_UNAVAILABLE, SHUTTING_DOWN, QUEUE_EXPIRED, KILL_SWITCH)


def exc_mro_names(exc):
    """Class names of the exception's MRO (leaf first, `object` dropped) for the C++ classifier."""
    return [c.__name__ for c in type(exc).__mro__ if c is not object][:MAX_EXC_MRO]


def is_sdk_class(cls):
    """True when `cls` is defined inside the Shioaji SDK package: module exactly "shioaji" or "shioaji.<sub>"
    (M3 P2-6: anchored - "shioaji_fake" / "shioajix" are NOT the SDK)."""
    mod = getattr(cls, "__module__", None)
    return isinstance(mod, str) and (mod == SDK_MODULE_PREFIX or mod.startswith(SDK_MODULE_PREFIX + "."))


def exc_proves_not_sent(exc, status):
    """M2 red-team P1-3: "definitely not sent" needs BOTH a not-sent class name in the MRO AND that very class being
    a Shioaji SDK class; a structured HTTP 429 counts only on an exception raised by the SDK itself."""
    mro = [c for c in type(exc).__mro__ if c is not object]
    if any(c.__name__ in NOT_SENT_EXC_NAMES and is_sdk_class(c) for c in mro):
        return True
    return status == 429 and any(is_sdk_class(c) for c in mro)


def exc_status_code(exc):
    """Structured HTTP status only. Message text cannot prove a mutation was unsent."""
    for attr in ("status_code", "http_status", "response"):
        try:
            val = getattr(exc, attr, None)
            if attr == "response":
                val = getattr(val, "status_code", None)
        except Exception:
            val = None
        if val in ("401", "403"):
            return int(val)
        if isinstance(val, int) and not isinstance(val, bool):
            return val
    return None


_SENSITIVE_EXTS = (".pfx", ".p12", ".ppk", ".key", ".pem", ".enc", ".cer", ".crt", ".env")
_SENSITIVE_KEYS = (
    "api_key", "apikey", "secret_key", "secretkey", "ca_passwd", "ca_password",
    "ca_path", "person_id", "password", "passwd", "bot_token", "master_key",
    "signing_key", "authorization",
)


def _is_sep(ch):
    return ord(ch) <= 0x20 or ch in "'\"<>()[]{},;="


def _is_alnum(ch):
    return ("0" <= ch <= "9") or ("A" <= ch <= "Z") or ("a" <= ch <= "z")


def _redact_paths(out):
    res = []
    i, n = 0, len(out)
    while i < n:
        if _is_sep(out[i]):
            res.append(out[i])
            i += 1
            continue
        j = i
        while j < n and not _is_sep(out[j]):
            j += 1
        end = j
        while end > i and out[end - 1] in ".:":
            end -= 1
        tok = out[i:end]
        low = tok.lower()
        if len(tok) >= 4 and (".gridtrader_secret" in low or any(low.endswith(ext) for ext in _SENSITIVE_EXTS)):
            res.append("[REDACTED_PATH]")
            res.append(out[end:j])
        else:
            res.append(out[i:j])
        i = j
    return "".join(res)


def _redact_kv(out):
    low = out.lower()
    res = []
    i, n = 0, len(out)
    while i < n:
        matched = False
        if i == 0 or (not _is_alnum(out[i - 1]) and out[i - 1] != "_"):
            for key in _SENSITIVE_KEYS:
                klen = len(key)
                if i + klen >= n or low[i:i + klen] != key:
                    continue
                p = i + klen
                if p < n and out[p] in "'\"":
                    p += 1
                while p < n and out[p] in " \t":
                    p += 1
                if p >= n or out[p] not in "=:":
                    continue
                sep = out[p]
                p += 1
                while p < n and out[p] in " \t":
                    p += 1
                quote = out[p] if (p < n and out[p] in "'\"") else ""
                if quote:
                    p += 1
                    v_end = p
                    while v_end < n and out[v_end] != quote:
                        v_end += 1
                    if v_end < n:
                        v_end += 1
                else:
                    v_end = p
                    while v_end < n and not _is_sep(out[v_end]):
                        v_end += 1
                res.append(out[i:i + klen] + sep + "[REDACTED]")
                i = v_end
                matched = True
                break
        if not matched:
            res.append(out[i])
            i += 1
    return "".join(res)


def _redact_tokens_ids_accts(out):
    # 1) Telegram bot token: bot<6+ digits>:<16+ token chars>
    pos = 0
    while True:
        idx = out.find("bot", pos)
        if idx == -1:
            break
        if idx > 0 and _is_alnum(out[idx - 1]):
            pos = idx + 3
            continue
        d = idx + 3
        while d < len(out) and "0" <= out[d] <= "9":
            d += 1
        if d - (idx + 3) >= 6 and d < len(out) and out[d] == ":":
            t = d + 1
            while t < len(out) and (_is_alnum(out[t]) or out[t] in "_-"):
                t += 1
            if t - (d + 1) >= 16:
                out = out[:idx] + "bot[REDACTED]" + out[t:]
                pos = idx + 13
                continue
        pos = idx + 3
    # 2) Taiwan National ID / ARC: [A-Z][1289]\d{8}
    i = 0
    while i + 10 <= len(out):
        left_ok = i == 0 or not _is_alnum(out[i - 1])
        right_ok = (i + 10 == len(out)) or not _is_alnum(out[i + 10])
        if left_ok and right_ok and "A" <= out[i] <= "Z" and out[i + 1] in "1289" and out[i + 2:i + 10].isdigit():
            out = out[:i] + "[REDACTED_ID]" + out[i + 10:]
            i += 13
            continue
        i += 1
    # 3) Raw Sinopac S- / H- broker account numbers (5..16 alnum chars with >= 4 digits)
    i = 0
    while i + 7 <= len(out):
        left_ok = i == 0 or not _is_alnum(out[i - 1])
        if left_ok and out[i] in "SH" and out[i + 1] == "-":
            j = i + 2
            digits = 0
            while j < len(out) and _is_alnum(out[j]):
                if "0" <= out[j] <= "9":
                    digits += 1
                j += 1
            span = j - (i + 2)
            if 5 <= span <= 16 and digits >= 4:
                masked = "%s-****%s" % (out[i], out[j - 4:j])
                out = out[:i] + masked + out[j:]
                i += len(masked)
                continue
        i += 1
    return out


def sanitize_sdk_error(text, extra_secrets=()):
    """Scrub credentials, CA/key paths, Taiwan IDs, raw Sinopac account IDs and bot tokens from SDK error messages."""
    out = str(text or "")
    if not out:
        return out
    needles = sorted({str(s).strip() for s in extra_secrets if s and len(str(s).strip()) >= 4},
                     key=len, reverse=True)
    for n in needles:
        out = out.replace(n, "[REDACTED]")
    out = _redact_paths(out)
    out = _redact_kv(out)
    out = _redact_tokens_ids_accts(out)
    return out


def sdk_error(exc, mutation=False):
    """Map an SDK exception to an RpcError (class names pass through verbatim).

    mutation=True (order.place / order.cancel / stock.reserve): the request may already have reached the
    exchange, so NOTHING is ever retryable and `outcome_unknown` is TRUE BY DEFAULT - the C++ side must reconcile
    (order.sync) and never blindly re-send.  Only a Shioaji SDK exception class in NOT_SENT_EXC_NAMES (or an SDK
    exception with HTTP 429) proves the request never left (exc_proves_not_sent), and OrderOutcomeUnknownError
    always stays unknown.  Read-only calls may be retried on timeouts / connection errors and never carry
    outcome_unknown."""
    names = exc_mro_names(exc)
    timeout = isinstance(exc, TimeoutError)
    connection = isinstance(exc, ConnectionError)
    data = {"exc_type": type(exc).__name__, "exc_module": type(exc).__module__, "exc_mro": names}
    status = exc_status_code(exc)
    raw_msg = str(exc) or type(exc).__name__
    # Session recovery is independent of dispatch evidence. Never use text to prove a mutation unsent.
    compact = "".join(raw_msg.lower().split()).replace("_", "")
    codes = (compact.partition(prefix)[2].lstrip(":=") for prefix in ("statuscode", "http", "httpstatus", "httperror"))
    http_401 = (compact == "401" or compact.startswith(("401unauthorized", "401:unauthorized", "401clienterror")) or
                any(code.startswith("401") and not code[3:4].isdigit() for code in codes))
    dead = (status in (401, 403) or http_401 or "tokenisexpired" in compact or
            any(token in compact for token in ("sessionnotestablished", "notconnected")) or
            any(name in ("AuthError", "TokenError") or name.startswith(("SessionNotEstablished", "NotConnected"))
                for name in names))
    if dead:
        data["status_code"] = 403 if status == 403 else 401
        data["session_invalid"] = True
    elif status is not None:
        data["status_code"] = status
    if mutation:
        forced_unknown = dead or any(n in OUTCOME_UNKNOWN_EXC_NAMES for n in names)
        not_sent = exc_proves_not_sent(exc, status)
        data["retryable"] = False
        data["outcome_unknown"] = bool(forced_unknown or not not_sent)
    else:
        data["retryable"] = bool(timeout or connection) and not data.get("session_invalid", False)
        data["outcome_unknown"] = False
    return RpcError(SDK_TIMEOUT if timeout else SDK_ERROR, sanitize_sdk_error(raw_msg), data)


def _raise_if_session_invalid(exc, mutation=False):
    """A fallback for missing SDK data must never conceal a dead session."""
    err = exc if isinstance(exc, RpcError) else sdk_error(exc, mutation)
    if isinstance(err.data, dict) and err.data.get("session_invalid"):
        raise err


def mutation_error_data(code, data, method=None):
    """Error `data` of a mutation method: always `retryable:false` and an explicit `outcome_unknown` - false only
    for sidecar-side errors raised before any SDK call (NOT_SENT_RPC_CODES); sdk_error() values are kept."""
    out = dict(data) if isinstance(data, dict) else {}
    out.setdefault("retryable", False)
    out.setdefault("outcome_unknown", code not in NOT_SENT_RPC_CODES)
    if method == "order.cancel" and out["outcome_unknown"] is False:
        out.setdefault("cancel_dispatched", False)
    return out


def call_sdk(fn, *args, mutation=False, **kwargs):
    """Invoke an SDK callable; RpcError passes through, anything else becomes sdk_error(exc, mutation)."""
    try:
        return fn(*args, **kwargs)
    except RpcError:
        raise
    except Exception as exc:
        raise sdk_error(exc, mutation)


def validate_session_open(sidecar, params):
    """Shared session.open validation incl. the tier firewall.  Returns (api_key, secret_key, simulation, sid)."""
    api_key = p_str(params, "api_key", max_len=512)
    secret_key = p_str(params, "secret_key", max_len=512)
    simulation = params.get("simulation", None)
    if not isinstance(simulation, bool):
        raise RpcError(INVALID_PARAMS, "param 'simulation' must be a boolean")
    if simulation != (sidecar.tier == "sim"):
        raise RpcError(TIER_MISMATCH, "this sidecar runs --tier %s and refuses simulation=%s sessions"
                       % (sidecar.tier, "true" if simulation else "false"), {"tier": sidecar.tier})
    if sidecar.tier == "live" and not (params.get("ca_path") and params.get("ca_passwd")):
        raise RpcError(INVALID_PARAMS, "live tier requires ca_path and ca_passwd (CA certificate activation)")
    return api_key, secret_key, simulation, session_id_for(api_key, simulation)


# ------------------------------------------------------------------------------------------------- sidecar
class Sidecar:
    def __init__(self, options, broker_factory):
        self.tier = options["tier"]
        self.options = options
        self.transport = "unix" if options.get("unix_socket") else "tcp"
        self.token = None
        self.token_event = threading.Event()
        self.stdin_closed = threading.Event()
        self.authenticated = False
        self.sock = None
        self.listener = None
        self.uds_path = None
        self.outq = queue.Queue()
        self.writer_done = threading.Event()
        self.state_lock = threading.Lock()
        self.shutting_down = False
        self.stats = {"requests": 0, "events_sent": 0, "events_dropped": 0, "events_invalid": 0, "errors": 0}
        self.lanes = {}
        self.lane_state = {}
        self.lane_state_lock = threading.Lock()
        self._lane_seq = 0
        self.kill_lock = threading.Lock()
        self.kill_gates = {}  # account ("stock"|"us"|"all") -> (seq, active)
        self.broker = broker_factory(self)
        self.methods = dict(self.broker.methods())

    def set_kill_gate(self, account, active, seq=0):
        acct = account if account in ("stock", "us", "all") else "stock"
        with self.kill_lock:
            prev_seq, prev_active = self.kill_gates.get(acct, (0, False))
            if (seq == 0 and prev_seq == 0) or seq > prev_seq:
                new_seq = seq if seq > 0 else prev_seq + 1
                self.kill_gates[acct] = (new_seq, bool(active))
                return new_seq, bool(active)
            return prev_seq, bool(prev_active)

    def is_kill_active(self, account="stock"):
        acct = "us" if canonical_account_type(account) == "H" else "stock"
        with self.kill_lock:
            if self.kill_gates.get("all", (0, False))[1]:
                return True
            return self.kill_gates.get(acct, (0, False))[1]

    @staticmethod
    def kill_error_data():
        return {"outcome_unknown": False, "retryable": False, "exc_type": "KillSwitchError",
                "exc_mro": ["KillSwitchError"]}

    # ---- logging / events -------------------------------------------------------------------------------
    def log(self, level, message):
        sys.stderr.write("[sidecar %s pid=%d] %s %s\n" % (self.tier, os.getpid(), level, message))
        sys.stderr.flush()
        if self.authenticated:
            self.emit("evt.log", {"level": level, "message": message, "ts_ns": time.time_ns()}, droppable=True)

    def emit(self, method, params, droppable=False):
        if not self.authenticated:
            return
        if droppable and self.outq.qsize() > TICK_QUEUE_HIGH_WATERMARK:
            self.stats["events_dropped"] += 1
            return
        try:
            line = encode_line({"jsonrpc": "2.0", "method": method, "params": to_wire(params)})
        except (TypeError, ValueError) as exc:
            sys.stderr.write("[sidecar] unserializable event %s: %s\n" % (method, exc))
            return
        if len(line) > MAX_LINE_BYTES:  # P1-2: never a line the client cannot frame
            self.note_invalid_event(method, "%d bytes exceeds max_line_bytes" % len(line))
            return
        self.stats["events_sent"] += 1
        self.outq.put(line)

    def note_invalid_event(self, method, reason):
        """An SDK event that cannot be forwarded safely (e.g. a tick without a usable simtrade flag) is dropped and
        counted (`sys.ping` -> stats.events_invalid); logged for the first 3 and then every 1000th occurrence."""
        with self.state_lock:
            self.stats["events_invalid"] += 1
            n = self.stats["events_invalid"]
        if n <= 3 or n % 1000 == 0:
            self.log("warn", "dropped invalid %s event (%s); %d dropped so far" % (method, reason, n))

    def _reply(self, rid, result, method=None):
        line = encode_line({"jsonrpc": "2.0", "id": rid, "result": to_wire(result)})
        if len(line) > MAX_LINE_BYTES:  # P1-2: an error reply instead of a line the client would have to drop
            data = {"result_bytes": len(line), "max_line_bytes": MAX_LINE_BYTES}
            if method in MUTATION_METHODS:  # the mutation DID run: its outcome is unknown, never "not sent"
                data.update(retryable=False, outcome_unknown=True)
            self._reply_error(rid, INTERNAL_ERROR, "%s result exceeds max_line_bytes (%d > %d)"
                              % (method or "reply", len(line), MAX_LINE_BYTES), data)
            return
        self.outq.put(line)

    def _reply_error(self, rid, code, message, data=None, direct_sock=None):
        self.stats["errors"] += 1
        err = {"code": code, "message": message}
        if data is not None:
            err["data"] = to_wire(data)
        line = encode_line({"jsonrpc": "2.0", "id": rid, "error": err})
        if direct_sock is not None:
            try:
                direct_sock.sendall(line)
            except OSError:
                pass
        else:
            self.outq.put(line)

    # ---- lifecycle ----------------------------------------------------------------------------------------
    def request_shutdown(self, reason, code=0):
        with self.state_lock:
            if self.shutting_down:
                return
            self.shutting_down = True
        threading.Thread(target=self._do_shutdown, args=(reason, code), name="sidecar-shutdown", daemon=True).start()

    def _do_shutdown(self, reason, code):
        sys.stderr.write("[sidecar %s pid=%d] shutdown: %s\n" % (self.tier, os.getpid(), reason))
        self.emit("evt.session", {"kind": "sidecar_exit", "reason": reason})
        closer = threading.Thread(target=self._close_broker, name="sidecar-logout", daemon=True)
        closer.start()
        closer.join(LOGOUT_TIMEOUT_S)
        if self.authenticated:
            self.outq.put(_STOP)
            self.writer_done.wait(2.0)
        for s in (self.sock, self.listener):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        if self.uds_path:
            try:
                os.unlink(self.uds_path)
            except OSError:
                pass
        try:
            sys.stdout.flush()
            sys.stderr.flush()
        finally:
            os._exit(code)

    def _close_broker(self):
        try:
            self.broker.close_all()
        except Exception as exc:
            sys.stderr.write("[sidecar] close_all failed: %s: %s\n" % (type(exc).__name__, exc))

    def _stdin_watcher(self):
        stream = sys.stdin.buffer
        try:
            first = stream.readline()
            if first:
                token = first.decode("ascii", "replace").strip()
                if 32 <= len(token) <= 512 and all(c.isalnum() or c in "-_" for c in token):
                    self.token = token
                else:
                    sys.stderr.write("[sidecar] invalid token line on stdin (need 32..512 chars [A-Za-z0-9_-])\n")
            self.token_event.set()
            if self.token is None:
                self.stdin_closed.set()
                return  # serve() reports "no valid token" and exits with code 3
            while stream.readline():
                    pass  # extra lines are ignored; only EOF matters
        except (OSError, ValueError):
            pass
        self.stdin_closed.set()
        self.token_event.set()
        self.request_shutdown("stdin_eof", 0)

    # ---- transport -----------------------------------------------------------------------------------------
    def _listen(self):
        if self.transport == "unix":
            if not hasattr(socket, "AF_UNIX"):
                raise RpcError(INTERNAL_ERROR, "AF_UNIX not available on this platform; use --tcp-host/--tcp-port")
            path = self.options["unix_socket"]
            if os.path.exists(path):
                os.unlink(path)  # stale socket from a crashed predecessor
            old_umask = os.umask(0o177)
            try:
                lst = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                lst.bind(path)
            finally:
                os.umask(old_umask)
            os.chmod(path, 0o600)
            self.uds_path = path
            lst.listen(1)
            self.listener = lst
            return {"transport": "unix", "path": path}
        host, port = self.options["tcp_host"], self.options["tcp_port"]
        lst = socket.socket(socket.AF_INET6 if ":" in host else socket.AF_INET, socket.SOCK_STREAM)
        lst.bind((host, port))
        lst.listen(1)
        self.listener = lst
        return {"transport": "tcp", "host": host, "port": lst.getsockname()[1]}

    @staticmethod
    def _read_line(sock, buf, deadline):
        while True:
            nl = buf.find(b"\n")
            if nl >= 0:
                return buf[:nl], buf[nl + 1:]
            if len(buf) > MAX_LINE_BYTES:
                raise ValueError("line too long")
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise socket.timeout("hello timeout")
            sock.settimeout(remaining)
            chunk = sock.recv(65536)
            if not chunk:
                raise ConnectionError("peer closed before hello")
            buf += chunk

    def _authenticate(self, conn):
        """First line must be sys.hello carrying the one-time token.  Returns leftover bytes or None."""
        try:
            line, rest = self._read_line(conn, b"", time.monotonic() + HELLO_TIMEOUT_S)
            msg = json.loads(line.decode("utf-8"))
        except (ValueError, UnicodeDecodeError) as exc:
            self._reply_error(None, PARSE_ERROR, "invalid hello line: %s" % exc, direct_sock=conn)
            return None
        except (OSError, ConnectionError):
            return None
        rid = msg.get("id") if isinstance(msg, dict) else None
        if not isinstance(msg, dict) or msg.get("method") != "sys.hello":
            self._reply_error(rid, HELLO_REQUIRED, "first request must be sys.hello", direct_sock=conn)
            return None
        params = msg.get("params") if isinstance(msg.get("params"), dict) else {}
        presented = params.get("token")
        if self.token is None or not isinstance(presented, str) or not constant_time_equal(presented, self.token):
            self._reply_error(rid, UNAUTHORIZED, "invalid or missing token", direct_sock=conn)
            return None
        self.token = None  # one-time: no later connection can ever authenticate
        self.authenticated = True
        hello_bytes = encode_line({"jsonrpc": "2.0", "id": rid, "result": to_wire(self._hello_result(params))})
        # Close the single-client listener before acknowledging sys.hello so a peer cannot race
        # a second TCP connect against the brief gap before the accept loop tears down.
        if self.listener is not None:
            try:
                self.listener.close()
            except OSError:
                pass
            self.listener = None
        conn.settimeout(None)
        conn.sendall(hello_bytes)
        return rest

    def _writer(self):
        while True:
            item = self.outq.get()
            if item is _STOP:
                break
            try:
                self.sock.sendall(item)
            except OSError:
                self.request_shutdown("socket_write_error", 1)
                break
        self.writer_done.set()

    def _lane_telemetry(self):
        now = time.monotonic()
        with self.lane_state_lock:
            snap = {k: dict(v) for k, v in self.lane_state.items()}
        out = {}
        for name, q in list(self.lanes.items()):
            st = snap.get(name, {})
            m = st.get("method")
            started = st.get("started", 0.0)
            out[name] = {
                "inflight_method": m or "",
                "inflight_age_ms": int(max(0.0, (now - started) * 1000.0)) if m else 0,
                "queue_depth": q.qsize(),
            }
        return out

    def _lane_worker(self, name, q):
        while True:
            raw = q.get()
            rid, method, fn, params, enqueued_mono = raw[2] if name == "order" else raw
            queued_ms = int(max(0.0, (time.monotonic() - enqueued_mono) * 1000.0))
            if method in KILL_GATED_METHODS and isinstance(params, dict):
                if self.is_kill_active(params.get("account") or "stock"):
                    self._reply_error(rid, KILL_SWITCH, "全域急停（Kill Switch）已啟動，已於送出前攔截",
                                      self.kill_error_data())
                    continue
            if (method in MUTATION_METHODS or method == "order.sync") and isinstance(params, dict):
                is_mut = method in MUTATION_METHODS
                qdata = lambda extra: mutation_error_data(QUEUE_EXPIRED, extra, method) if is_mut else dict(
                    extra, retryable=True, outcome_unknown=False)
                max_q = params.get("max_queue_ms")
                if isinstance(max_q, int) and not isinstance(max_q, bool) and max_q > 0 and queued_ms > max_q:
                    data = qdata({"queued_ms": queued_ms, "max_queue_ms": max_q})
                    self._reply_error(rid, QUEUE_EXPIRED,
                                      "%s expired in sidecar queue (%dms > %dms, never sent to SDK)"
                                      % (method, queued_ms, max_q), data)
                    continue
                req_to = params.get("timeout_ms")
                min_rem = 1000 if method == "order.sync" else 500
                if isinstance(req_to, int) and not isinstance(req_to, bool) and req_to > 0 and queued_ms > 0:
                    rem_to = req_to - queued_ms
                    if rem_to < min_rem:
                        data = qdata({"queued_ms": queued_ms, "remaining_ms": rem_to})
                        self._reply_error(rid, QUEUE_EXPIRED,
                                          "%s budget exhausted in sidecar queue (%dms queued, never sent to SDK)"
                                          % (method, queued_ms), data)
                        continue
                    params = dict(params, timeout_ms=rem_to)
            with self.lane_state_lock:
                self.lane_state[name] = {"method": method, "started": time.monotonic()}
            try:
                result = fn(params)
                if result is not NO_REPLY:
                    self._reply(rid, result, method)
            except RpcError as exc:
                data = mutation_error_data(exc.code, exc.data, method) if method in MUTATION_METHODS else exc.data
                self._reply_error(rid, exc.code, exc.message, data)
            except Exception as exc:  # sidecar bug: never let a lane die
                err = sdk_error(exc, mutation=method in MUTATION_METHODS)
                if err.data.get("session_invalid"):
                    self._reply_error(rid, err.code, err.message, err.data)
                    continue
                data = {"exc_type": type(exc).__name__, "exc_module": type(exc).__module__}
                if method in MUTATION_METHODS:
                    # e.g. the SDK accepted the order but converting the Trade failed: the order may exist.
                    data.update(retryable=False, outcome_unknown=True)
                self._reply_error(rid, INTERNAL_ERROR, "%s failed: %s" % (method, sanitize_sdk_error(str(exc))), data)
            finally:
                with self.lane_state_lock:
                    self.lane_state[name] = {"method": None, "started": 0.0}

    def _lane(self, name):
        q = self.lanes.get(name)
        if q is None:
            q = queue.PriorityQueue() if name == "order" else queue.Queue()
            self.lanes[name] = q
            threading.Thread(target=self._lane_worker, args=(name, q), name="lane-" + name, daemon=True).start()
        return q

    # ---- dispatch -------------------------------------------------------------------------------------------
    def _hello_result(self, params):
        return {
            "protocol_version": PROTOCOL_VERSION,
            "sidecar_version": SIDECAR_VERSION,
            "tier": self.tier,
            "pid": os.getpid(),
            "python": sys.version.split()[0],
            "transport": self.transport,
            "sdk": self.broker.sdk_info(),
            "methods": sorted(list(self.methods.keys()) + ["sys.hello", "sys.ping", "sys.shutdown", "sys.kill_gate"]),
            "events": list(EVENTS),
            "max_line_bytes": MAX_LINE_BYTES,
            "server_time_ns": time.time_ns(),
            "client": params.get("client"),
        }

    def _handle_line(self, raw):
        self.stats["requests"] += 1
        try:
            msg = json.loads(raw.decode("utf-8"))
        except (ValueError, UnicodeDecodeError) as exc:
            self._reply_error(None, PARSE_ERROR, "parse error: %s" % exc)
            return
        if isinstance(msg, list):
            self._reply_error(None, INVALID_REQUEST, "batch requests are not supported (one request per line)")
            return
        if not isinstance(msg, dict):
            self._reply_error(None, INVALID_REQUEST, "request must be a JSON object")
            return
        rid = msg.get("id")
        if msg.get("jsonrpc") != "2.0" or not isinstance(msg.get("method"), str) or "id" not in msg or \
                isinstance(rid, bool) or not isinstance(rid, (int, str)):
            self._reply_error(rid if isinstance(rid, (int, str)) and not isinstance(rid, bool) else None,
                              INVALID_REQUEST, "need jsonrpc=\"2.0\", string method and integer/string id")
            return
        params = msg.get("params", {})
        if params is None:
            params = {}
        method = msg["method"]

        def mdata(code):  # a mutation refused here never reached the SDK: outcome_unknown false
            return mutation_error_data(code, None, method) if method in MUTATION_METHODS else None

        if not isinstance(params, dict):
            self._reply_error(rid, INVALID_PARAMS, "params must be a JSON object", mdata(INVALID_PARAMS))
            return
        if self.shutting_down:
            self._reply_error(rid, SHUTTING_DOWN, "sidecar is shutting down", mdata(SHUTTING_DOWN))
            return
        if method == "sys.hello":
            self._reply(rid, self._hello_result(params))
        elif method == "sys.ping":
            self._reply(rid, {
                "pong": True,
                "nonce": params.get("nonce"),
                "server_time_ns": time.time_ns(),
                "monotonic_ns": time.monotonic_ns(),
                "stats": dict(self.stats, queue_depth=self.outq.qsize(), sessions=self.broker.session_count()),
                "lanes": self._lane_telemetry(),
            })
        elif method == "sys.kill_gate":
            acct = params.get("account") if isinstance(params.get("account"), str) else "stock"
            if acct not in ("stock", "us", "all"):
                self._reply_error(rid, INVALID_PARAMS, "param 'account' must be stock, us, or all")
                return
            active = params.get("active")
            if not isinstance(active, bool):
                self._reply_error(rid, INVALID_PARAMS, "param 'active' must be a boolean")
                return
            seq = params.get("seq", 0)
            if isinstance(seq, bool) or not isinstance(seq, int) or seq < 0:
                seq = 0
            applied_seq, applied_active = self.set_kill_gate(acct, active, seq)
            self._reply(rid, {"ok": True, "account": acct, "active": applied_active, "seq": applied_seq})
        elif method == "sys.shutdown":
            self._reply(rid, {"ok": True, "reason": "sys.shutdown"})
            self.request_shutdown("sys.shutdown", 0)
        else:
            entry = self.methods.get(method)
            if entry is None:
                self._reply_error(rid, METHOD_NOT_FOUND, "unknown method '%s'" % method)
                return
            if method in KILL_GATED_METHODS and self.is_kill_active(params.get("account") or "stock"):
                self._reply_error(rid, KILL_SWITCH, "全域急停（Kill Switch）已啟動，已於送出前攔截",
                                  self.kill_error_data())
                return
            lane, fn = entry
            item = (rid, method, fn, params, time.monotonic())
            if lane == "order":
                self._lane_seq += 1
                prio = 0 if method in MUTATION_METHODS else 1
                self._lane(lane).put((prio, self._lane_seq, item))
            else:
                self._lane(lane).put(item)

    # ---- main -----------------------------------------------------------------------------------------------
    def serve(self):
        for sig in ("SIGTERM", "SIGINT", "SIGHUP"):
            if hasattr(signal, sig):
                try:
                    signal.signal(getattr(signal, sig), lambda signum, frame: self.request_shutdown("signal", 0))
                except (ValueError, OSError):
                    pass
        threading.Thread(target=self._stdin_watcher, name="stdin-watcher", daemon=True).start()
        if not self.token_event.wait(self.options["token_timeout"]) or self.token is None:
            sys.stderr.write("[sidecar] no valid token on stdin within %.0fs\n" % self.options["token_timeout"])
            return 3
        try:
            endpoint = self._listen()
        except (OSError, RpcError) as exc:
            sys.stderr.write("[sidecar] cannot listen: %s\n" % exc)
            return 5
        ready = dict(endpoint, event="ready", pid=os.getpid(), tier=self.tier, protocol_version=PROTOCOL_VERSION)
        sys.stdout.write(json.dumps(ready, separators=(",", ":")) + "\n")
        sys.stdout.flush()
        try:
            # Route post-ready SDK/C stdout output to stderr (log file) so an unread 64 KiB pipe never stalls the sidecar.
            os.dup2(2, 1)
        except OSError:
            pass

        attempts = 0
        rest = None
        self.listener.settimeout(0.5)
        while rest is None:
            if self.shutting_down:
                return 0
            try:
                conn, _ = self.listener.accept()
            except socket.timeout:
                continue
            except OSError:
                return 0 if self.shutting_down else 5
            rest = self._authenticate(conn)
            if rest is None:
                try:
                    conn.close()
                except OSError:
                    pass
                attempts += 1
                if attempts >= MAX_AUTH_ATTEMPTS:
                    sys.stderr.write("[sidecar] too many failed authentication attempts\n")
                    self.request_shutdown("auth_failed", 4)
                    return 4
                continue
            self.sock = conn
        if self.listener is not None:
            try:
                self.listener.close()  # single client for the lifetime of the process
            except OSError:
                pass
            self.listener = None
        threading.Thread(target=self._writer, name="sidecar-writer", daemon=True).start()
        self.log("info", "client authenticated over %s" % self.transport)

        buf = rest
        reason = "client_disconnected"
        while not self.shutting_down:
            nl = buf.find(b"\n")
            if nl >= 0:
                line, buf = buf[:nl], buf[nl + 1:]
                if line.strip():
                    self._handle_line(line)
                continue
            if len(buf) > MAX_LINE_BYTES:
                self._reply_error(None, INVALID_REQUEST, "line exceeds %d bytes" % MAX_LINE_BYTES)
                reason = "line_too_long"
                break
            try:
                chunk = self.sock.recv(65536)
            except OSError:
                break
            if not chunk:
                break
            buf += chunk
        self.request_shutdown(reason, 0)
        return 0


# ------------------------------------------------------------------------------------------- SDK shapes
def _sig_accepts_kwarg(obj, name):
    sig = getattr(obj, "__text_signature__", None)
    if isinstance(sig, str) and "(" in sig and ")" in sig:
        inner = sig[sig.find("(") + 1:sig.rfind(")")]
        parts = [p.strip() for p in inner.split(",")]
        if "/" in parts:
            parts = parts[parts.index("/") + 1:]  # params before '/' are positional-only
        for part in parts:
            if not part or part == "*":
                continue
            if part.startswith("**"):
                return True
            if part.startswith("*"):
                continue  # *args is positional varargs, never a keyword param
            part = part.split("=", 1)[0].split(":", 1)[0].strip()
            if part == name:
                return True
        return False
    return None


def accepts_kwarg(cls, name):
    """M4 P2-12 + V-P1-16: True when constructing `cls` (or calling callable `cls`) accepts keyword `name`.
    Supports Pydantic models (v2 `model_fields`, v1 `__fields__`), plain Python functions/classes
    (`__code__` / `__init__.__code__`), and Rust/PyO3 native classes & methods (`__text_signature__`,
    e.g. Shioaji 1.8.0 `StockOrder` / `Order`). Never mistakes `object.__init__` for `**kwargs`. Pure stdlib."""
    for attr in ("model_fields", "__fields__"):
        try:
            fields = getattr(cls, attr, None)
        except Exception as exc:
            _raise_if_session_invalid(exc)
            fields = None
        if isinstance(fields, dict):
            return name in fields
    code = getattr(cls, "__code__", None) or getattr(getattr(cls, "__init__", None), "__code__", None)
    if code is not None:
        if code.co_flags & 0x08:  # CO_VARKEYWORDS: **kwargs
            return True
        posonly = getattr(code, "co_posonlyargcount", 0)
        return name in code.co_varnames[posonly:code.co_argcount + code.co_kwonlyargcount]
    targets = [cls]
    init_fn = getattr(cls, "__init__", None)
    if init_fn is not None and init_fn is not object.__init__:
        targets.append(init_fn)
    new_fn = getattr(cls, "__new__", None)
    if new_fn is not None and new_fn is not object.__new__:
        targets.append(new_fn)
    for target in targets:
        res = _sig_accepts_kwarg(target, name)
        if res is not None:
            return res
    return False


def sdk_unit(sj, name):
    """M4 P2-12: "Share" / "Common" -> the SDK enum (sj.constant.Unit.Share, older SDKs: sj.Unit.Share), never the
    raw string (list_positions(unit="Share") is silently treated as LOTS by the SDK).  The string is the last
    resort only when the SDK exposes no Unit enum at all."""
    for holder in (getattr(sj, "constant", None), sj):
        unit_enum = getattr(holder, "Unit", None) if holder is not None else None
        member = getattr(unit_enum, name, None) if unit_enum is not None else None
        if member is not None:
            return member
    return name


# ------------------------------------------------------------------------------------------- slim Trade wire
# M3 red-team P1-2: order.sync / order.place / order.cancel carry ONLY the Trade fields the C++ brokers consume
# (ShioajiTWBroker / ShioajiUSBroker parse_trade, inspect_cancel_response, the account filter) - never a full
# to_wire(trade) dump with the whole Contract, so hundreds of trades stay far below max_line_bytes.
TRADE_WIRE_FIELDS = {
    "trade": ("avg_price",),
    "contract": ("code", "exchange", "security_type", "currency"),
    "order": ("id", "seqno", "ordno", "action", "price", "quantity", "avg_price", "price_type", "order_type", "time_in_force", "tif",
              "order_lot", "order_cond", "custom_field", "currency", "trade_date", "session", "all_or_none"),
    "account": ("account_id", "account_type", "broker_id"),
    "status": ("id", "status", "status_code", "msg", "order_quantity", "deal_quantity", "cancel_quantity",
               "quantity", "price",
               "avg_price", "modified_price", "order_datetime", "order_ts", "canonical_trade_date",
               "raw_status", "malformed_deals", "deal_conflict", "deal_data_anomaly", "price_conflict", "identity_conflict",
               "unverified_cancel", "cancel_evidence_conflict"),
    "deal": ("seq", "seqno", "price", "quantity", "ts"),
}
_ABSENT = object()


def _field_of(obj, name, strict=False):
    if obj is None:
        return _ABSENT
    if isinstance(obj, dict):
        return obj.get(name, _ABSENT)
    try:
        return getattr(obj, name, _ABSENT)
    except Exception as exc:
        if strict:
            raise
        _raise_if_session_invalid(exc)
        return _ABSENT


def _pick_fields(obj, kind):
    out = {}
    if kind in ("order", "status", "deal"):
        marker = _field_of(obj, "invalid_numeric_fields", strict=True)
        if marker is not _ABSENT and marker is not None and marker is not False:
            out["invalid_numeric_fields"] = True
    for name in TRADE_WIRE_FIELDS[kind]:
        value = _field_of(obj, name, strict=True)
        if value is not _ABSENT:
            out[name] = to_wire(value)
            # Preserve raw conversion failures separately from genuinely absent/optional values.
            if value is not None and out[name] is None and name in (
                    "quantity", "price", "order_quantity", "deal_quantity", "cancel_quantity", "avg_price"):
                out["invalid_numeric_fields"] = True
    return out


def _slim_deals(deals, status):
    try:
        if _is_sequence_like(deals):
            items = [_pick_fields(item, "deal") for item in list(deals)]
            if any(item.get("invalid_numeric_fields") for item in items):
                status["invalid_numeric_fields"] = True
            return items
    except Exception as exc:
        _raise_if_session_invalid(exc)
    status["malformed_deals"] = True
    return None


def _account_key(acct):
    kind = _canonical_acct_type(acct)
    ids = [_field_of(acct, key) for key in ("broker_id", "account_id")]
    if kind not in ("H", "S") or any(not isinstance(v, str) or not v.strip() for v in ids):
        return None
    return kind, ids[0].strip(), ids[1].strip()


def _tw_lot_multiplier(raw):
    lot = str(getattr(raw, "value", raw) or "").strip().upper()
    if lot.startswith(("STOCKORDERLOT.", "ORDERLOT.")):
        lot = lot.split(".", 1)[1]
    if lot in ("INTRADAYODD", "ODD"):
        return 1
    if lot in ("COMMON", "FIXING", "BLOCKTRADE"):
        return 1000
    return None


def _order_terms(order, is_us):
    """Normalize the SDK's optional aliases without letting one field hide a contradiction."""
    kind = tif = None
    for key in ("price_type", "time_in_force", "tif", "order_type"):
        raw = order.get(key)
        if raw is None:
            continue
        if not isinstance(raw, str):
            return None
        token = raw.strip().upper()
        if not token:
            continue
        if token.startswith(("STOCKPRICETYPE.", "PRICETYPE.", "ORDERTYPE.", "TIMEINFORCE.", "TIF.")):
            token = token.split(".", 1)[1]
        if token in PRICE_TYPES:
            if key in ("time_in_force", "tif") or (kind and kind != token):
                return None
            kind = token
        else:
            # Legacy order_type also carries ROD/IOC/FOK/DAY/ATC on some SDK versions.
            if key == "price_type" or token not in TIME_IN_FORCE + US_TIME_IN_FORCE:
                return None
            if token in ("DAY", "ROD"):
                token = "DAY" if is_us else "ROD"
            if tif and tif != token:
                return None
            tif = token
    if tif == "ATC":
        if not is_us or kind == "MKT":
            return None
        kind = "LMT"
    return kind, tif


def trade_to_slim_wire(trade):
    """{contract{...}, order{..., account{...}}, status{..., deals[]}} with the TRADE_WIRE_FIELDS only."""
    def present(v):
        return v is not _ABSENT and v is not None

    # Keep each reported average as a decimal wire value. Never replace it with a rounded order price.
    out = _pick_fields(trade, "trade")
    contract, order, status = (_field_of(trade, k) for k in ("contract", "order", "status"))
    if present(contract):
        out["contract"] = _pick_fields(contract, "contract")
    if present(order):
        o = _pick_fields(order, "order")
        account = _field_of(order, "account")
        # Never supply missing ownership from the session. list_trades can span accounts.
        a_wire = {}
        for key in TRADE_WIRE_FIELDS["account"]:
            value = _field_of(account, key)
            if key == "account_type" and present(value):
                value = canonical_account_type(value)
            a_wire[key] = value.strip() if isinstance(value, str) and value.strip() else None
        o["account"] = a_wire
        out["order"] = o
    if present(status):
        s = _pick_fields(status, "status")
        if out.get("order", {}).get("invalid_numeric_fields"):
            s["invalid_numeric_fields"] = True
        try:
            deals = _field_of(status, "deals", strict=True)
        except Exception as exc:
            _raise_if_session_invalid(exc)
            deals = _ABSENT
            s["malformed_deals"] = True
        if present(deals):
            s["deals"] = _slim_deals(deals, s)
        out["status"] = s
    return out


# --------------------------------------------------------------------------------------------- Shioaji broker
class _Session:
    def __init__(self, sid, api, simulation, accounts, us_account=None, login_id=0):
        self.sid = sid
        self.api = api
        self.simulation = simulation
        self.accounts = accounts
        self.us_account = us_account if us_account is not None else find_us_account(api, accounts)
        self.login_id = login_id  # per-sidecar login generation (session.open force / expect_login_id, P1-3)
        self.subscriptions = set()
        self.lock = threading.Lock()
        # V-P1-13: mutation barrier preventing concurrent query-lane logout while order-lane SDK calls are in flight.
        self.drain_cond = threading.Condition(self.lock)
        self.active_mutations = 0
        self.draining = False

    def begin_mutation(self):
        with self.lock:
            if self.draining:
                raise RpcError(QUEUE_EXPIRED, "session '%s' is re-logging in or closing" % self.sid[:12],
                               {"outcome_unknown": False})
            self.active_mutations += 1

    def end_mutation(self):
        with self.lock:
            self.active_mutations = max(0, self.active_mutations - 1)
            if self.active_mutations == 0:
                self.drain_cond.notify_all()

    def drain(self, timeout_sec=15.0):
        deadline = time.monotonic() + max(0.1, float(timeout_sec))
        with self.lock:
            self.draining = True
            while self.active_mutations > 0:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    return False
                self.drain_cond.wait(rem)
            return True

    @property
    def stock_account(self):
        return _find_account(getattr(self.api, "stock_account", None), self.accounts, "S")


class ShioajiBroker:
    """Thin adapter over the Shioaji 1.8 synchronous client.  Values pass through as-is (statuses, exception
    class names); only floats/Decimals are stringified by to_wire()."""

    def __init__(self, sidecar):
        self.sc = sidecar
        self.sessions = {}
        self._relogging = set()
        self.lock = threading.Lock()
        self._sj = None
        self._login_seq = 0

    # ---- plumbing ----
    def methods(self):
        return {
            "session.open": ("query", self.session_open),
            "session.close": ("query", self.session_close),
            "session.usage": ("query", self.session_usage),
            "session.ca_expiry": ("query", self.session_ca_expiry),
            "contract.fetch": ("query", self.contract_fetch),
            "contract.get": ("query", self.contract_get),
            "contract.info": ("query", self.contract_info),
            "quote.subscribe": ("quote", self.quote_subscribe),
            "quote.unsubscribe": ("quote", self.quote_unsubscribe),
            "quote.snapshots": ("quote", self.quote_snapshots),
            "order.place": ("order", self.order_place),
            "order.cancel": ("order", self.order_cancel),
            "order.sync": ("order", self.order_sync),
            "account.positions": ("query", self.account_positions),
            "account.balance": ("query", self.account_balance),
            "account.settlements": ("query", self.account_settlements),
            "stock.reserve": ("order", self.stock_reserve),
            "stock.reserve_summary": ("query", self.stock_reserve_summary),
            "stock.reserve_detail": ("query", self.stock_reserve_detail),
        }

    def sdk_info(self):
        mod = sys.modules.get("shioaji")
        return {"name": "shioaji", "loaded": mod is not None,
                "version": getattr(mod, "__version__", None) if mod is not None else None}

    def session_count(self):
        with self.lock:
            return len(self.sessions)

    def _sdk(self):
        if self._sj is None:
            try:
                import shioaji  # the wrapped SDK itself (lazy: transport works without it)
            except Exception as exc:
                raise RpcError(SDK_UNAVAILABLE, "shioaji import failed: %s: %s" % (type(exc).__name__, exc))
            self._sj = shioaji
        return self._sj

    @staticmethod
    def _call(fn, *args, **kwargs):
        """Read-only / session SDK call (timeouts and dropped connections are retryable)."""
        return call_sdk(fn, *args, **kwargs)

    @staticmethod
    def _mutate(fn, *args, **kwargs):
        """SDK call inside an order mutation: never retryable, timeouts => outcome_unknown (see sdk_error)."""
        return call_sdk(fn, *args, mutation=True, **kwargs)

    def _session(self, params):
        sid = p_str(params, "session_id", max_len=64)
        req_lid = p_int(params, "login_id", required=False, minimum=1, maximum=2 ** 62) if isinstance(params, dict) else None
        with self.lock:
            sess = self.sessions.get(sid)
            relogging = sid in self._relogging
        if sess is None:
            if relogging:
                # V-P1-13: sibling market RPC during shared-session forced re-login gets a transient NotSentPreSdk error,
                # NOT SESSION_NOT_FOUND (-32011), so it is not spuriously torn down during login/fetch_contracts.
                raise RpcError(QUEUE_EXPIRED, "session '%s' re-login in progress" % sid[:12],
                               {"outcome_unknown": False})
            raise RpcError(SESSION_NOT_FOUND, "no open session '%s'" % sid, {"outcome_unknown": False})
        if req_lid is not None and sess.login_id > 0 and sess.login_id != req_lid:
            raise RpcError(SESSION_NOT_FOUND, "session '%s' login_id mismatch (%d != %d)" % (sid[:12], req_lid, sess.login_id),
                           {"outcome_unknown": False, "retryable": False})
        return sess

    def _account(self, sess, kind="stock"):
        if kind == "us":
            acc = _find_account(sess.us_account, sess.accounts, "H")
            if acc is None:
                raise RpcError(ACCOUNT_NOT_FOUND, "session has no US (H) sub-brokerage account")
            return acc
        acc = sess.stock_account
        if acc is None:
            raise RpcError(ACCOUNT_NOT_FOUND, "session has no stock account")
        return acc

    def _contract(self, sess, code, region="TW"):
        if region == "US":  # protocol 1.1: US 複委託 contracts live in the v2 namespace only
            v2 = self._call(getattr, sess.api, "contracts", None)
            getter = self._call(getattr, v2, "get", None)
            if not callable(getter):
                raise RpcError(SDK_UNAVAILABLE, "SDK has no v2 contracts.get (US contracts need Shioaji >= 1.8)")
            try:
                c = getter(code, region="US")
            except Exception as exc:
                _raise_if_session_invalid(exc)
                c = None
            if c is None:
                raise RpcError(CONTRACT_NOT_FOUND, "US contract '%s' not found (region=US)" % code)
            return c
        api = sess.api
        v1 = self._call(getattr, api, "Contracts", None)
        stocks = self._call(getattr, v1, "Stocks", None)
        if stocks is not None:
            try:
                c = stocks[code]
                if c is not None:
                    return c
            except Exception as exc:
                _raise_if_session_invalid(exc)
        v2 = self._call(getattr, api, "contracts", None)
        getter = self._call(getattr, v2, "get", None)
        if callable(getter):
            try:
                c = getter(code, region="TW", security_type="STK")
                if c is not None:
                    return c
            except Exception as exc:
                _raise_if_session_invalid(exc)
        raise RpcError(CONTRACT_NOT_FOUND, "contract '%s' not found (fetch contracts first?)" % code)

    @staticmethod
    def _parse_nonneg_frac(raw):
        """Parse non-negative decimal without importing `decimal` (sidecar purity rule): returns (int_val, scale) or None."""
        if raw is None or isinstance(raw, bool):
            return None
        if isinstance(raw, int):
            return (raw, 0) if raw >= 0 else None
        if not isinstance(raw, (float, str)) and type(raw).__name__ != "Decimal":
            return None
        txt = plain_decimal(raw)
        if txt is None or txt.startswith("-"):
            return None
        whole, dot, frac = txt.partition(".")
        if not whole.isdigit() or (dot and not frac.isdigit()):
            return None
        return (int(whole + frac), len(frac) if dot else 0)

    @staticmethod
    def _add_frac(a, b):
        s = max(a[1], b[1])
        return (a[0] * (10 ** (s - a[1])) + b[0] * (10 ** (s - b[1])), s)

    @staticmethod
    def _cmp_frac(a, b):
        s = max(a[1], b[1])
        return a[0] * (10 ** (s - a[1])) - b[0] * (10 ** (s - b[1]))

    @staticmethod
    def _is_integral_frac(a):
        return a[1] == 0 or (a[0] % (10 ** a[1])) == 0

    @staticmethod
    def _wire_frac(value):
        units, places = value
        if not places:
            return str(units)
        digits = str(units).zfill(places + 1)
        return (digits[:-places] + "." + digits[-places:]).rstrip("0").rstrip(".")

    @classmethod
    def _average_matches(cls, reported, gross, quantity, is_us):
        """Compare a complete execution sum at the adapter's 8 places or the US SDK's 6 places."""
        numerator = gross[0] * 10 ** (quantity[1] + 8)
        denominator = quantity[0] * 10 ** gross[1]
        floor8, remainder = divmod(numerator, denominator)
        half_even = floor8 + int(2 * remainder > denominator or
                                 (2 * remainder == denominator and floor8 % 2 == 1))
        return (cls._cmp_frac(reported, (half_even, 8)) == 0 or
                (is_us and cls._cmp_frac(reported, ((floor8 + 50) // 100, 6)) == 0))

    @staticmethod
    def _norm_deal_ts_ms(ts_raw):
        """Normalize deal timestamp into integer milliseconds (matching C++ shioaji_deals.cpp sec/ms/us/ns rules)."""
        if ts_raw is None or isinstance(ts_raw, bool):
            return None
        s = str(ts_raw).strip()
        if not s:
            return None
        frac = ShioajiBroker._parse_nonneg_frac(ts_raw)
        if frac is not None:
            # Convert (int_val, scale) to integer epoch value: handle sec (1e9..1e10), ms (1e12..1e13), us, ns
            whole = frac[0] // (10 ** frac[1])
            if 100_000_000 <= whole < 10_000_000_000:
                # Seconds (possibly fractional) -> milliseconds
                if frac[1] <= 3:
                    return str(frac[0] * (10 ** (3 - frac[1])))
                return str(frac[0] // (10 ** (frac[1] - 3)))
            if 10_000_000_000_000 <= whole < 10_000_000_000_000_000:
                return str(whole // 1000)  # microseconds -> ms
            if whole >= 10_000_000_000_000_000:
                return str(whole // 1_000_000)  # nanoseconds -> ms
            return str(whole)
        utc_ms = ShioajiBroker._iso_epoch_ms(s, require_zone=True)
        return str(utc_ms) if utc_ms is not None else s

    @classmethod
    def _is_zero_deal_ts(cls, ts_raw):
        """Explicit epoch zero (0, 0.0, "0", "-0.0"). A missing or blank timestamp is unknown, not zero."""
        frac = cls._parse_nonneg_frac(ts_raw)
        return frac is not None and frac[0] == 0

    @classmethod
    def _deal_decimal(cls, raw):
        """Non-negative decimal that fits the adapter's 8 places in 64 bits, else None."""
        value = cls._parse_nonneg_frac(raw)
        if value and (value[1] > 8 or value[0] * 10 ** (8 - value[1]) > 9223372036854775807):
            return None
        return value

    @classmethod
    def _strip_us_synthetic_deals(cls, deals, deal_qty):
        """Shioaji 1.8.1 US polls can leak a synthetic aggregate row (seq "1", ts 0) next to the real dated fills.

        "clean":    the deals without that row. The dated fills alone match deal_quantity and the row's price.
        "conflict": the rows contradict each other or deal_quantity. Quarantine them, never sum them.
        "none":     nothing to normalize, ordinary validation applies.
        Mirrors strip_us_synthetic_deals in backend_cpp/src/broker/shioaji_deal_evidence.hpp.
        """
        synthetic, synthetic_rows = None, 0
        fills = {}  # complete dated rows, one per sequence
        seen, listed = set(), (0, 0)  # quantity of all real rows, counting a resent sequence once
        complete, undated, cleaned = True, False, []
        for item in deals:
            row = item if isinstance(item, dict) else {}
            seq, seqno = (str(v).strip() if v is not None else "" for v in (row.get("seq"), row.get("seqno")))
            seq = "" if seq and seqno and seq != seqno else seq or seqno
            qty, px = cls._deal_decimal(row.get("quantity")), cls._deal_decimal(row.get("price"))
            usable = seq and qty and qty[0] and px and px[0] and not row.get("invalid_numeric_fields")
            if not usable:
                complete = False
            if seq == "1" and cls._is_zero_deal_ts(row.get("ts")):
                synthetic, synthetic_rows = (qty, px), synthetic_rows + 1
                continue
            ts = cls._norm_deal_ts_ms(row.get("ts")) or ""
            dated = ts.isdigit() and int(ts) >= 1_000_000_000_000
            if not dated:
                undated = True
            if qty and (not seq or seq not in seen):
                listed = cls._add_frac(listed, qty)
                seen.add(seq)
            if not usable or not dated:
                complete = False
                continue
            fill = (qty, px, ts)
            if fills.setdefault(seq, fill) != fill:
                complete = False
            cleaned.append(item)
        if not synthetic_rows:
            # One execution may be listed twice, with and without its time: the total must not exceed deal_quantity.
            oversum = fills and undated and deal_qty and deal_qty[0] and cls._cmp_frac(listed, deal_qty) > 0
            return ("conflict" if oversum else "none", None)
        if synthetic_rows == len(deals):
            return ("none", None)
        if (synthetic_rows > 1 or not complete or deal_qty is None or cls._cmp_frac(listed, deal_qty) != 0 or
                cls._cmp_frac(synthetic[0], deal_qty) > 0):
            return ("conflict", None)
        qty, px = synthetic
        if cls._cmp_frac(qty, deal_qty) == 0:  # A full row repeats the average.
            gross = (0, 0)
            for fill_qty, fill_px, _ in fills.values():
                gross = cls._add_frac(gross, (fill_qty[0] * fill_px[0], fill_qty[1] + fill_px[1]))
            priced = cls._average_matches(px, gross, deal_qty, True)
        else:  # A stale partial one must at least lie within the fills' range.
            gaps = [cls._cmp_frac(px, fill_px) for _, fill_px, _ in fills.values()]
            priced = min(gaps) <= 0 <= max(gaps)
        return ("clean", cleaned) if priced else ("conflict", None)

    @classmethod
    def _enforce_cancel_evidence_on_wire(cls, wire, is_us):
        """P1-05B + C01 + M15 + R11-11: mirror native/C++ cancel & deal-conflict verification on default Python sidecar."""
        if not isinstance(wire, dict):
            return wire
        trade_obj = wire.get("trade") if isinstance(wire.get("trade"), dict) else {}
        order_obj = trade_obj.get("order") if isinstance(trade_obj.get("order"), dict) else {}
        st_obj = trade_obj.get("status") if isinstance(trade_obj.get("status"), dict) else {}
        orig_status = str(wire.get("status") or st_obj.get("status") or "").strip()
        def status_token(value):
            tail = str(value or "").rsplit(".", 1)[-1].lower()
            return "".join(ch for ch in tail if ch not in "_- \t")

        compact = status_token(orig_status)
        pending_cancel = compact in (
            "pendingcancel", "pendingcancelation", "pendingcancellation", "cancelling", "canceling",
            "cancelsubmitted", "cancelrequested", "cancelsent", "precancel", "waitcancel", "cancelpending"
        )
        terminal_cancel = compact in ("cancelled", "canceled", "expired")
        unknown_cancel_like = (not pending_cancel) and (not terminal_cancel) and (("cancel" in compact) or ("expire" in compact))
        rejection = compact in ("failed", "rejected")
        contract = trade_obj.get("contract")
        order_qty = cls._parse_nonneg_frac(order_obj.get("quantity"))
        shape_ok = (isinstance(st_obj.get("status"), str) and st_obj["status"].strip() and
                    isinstance(contract, dict) and isinstance(contract.get("code"), str) and
                    contract["code"].strip() and cls._norm_action(order_obj.get("action")) in ("BUY", "SELL") and
                    order_qty is not None and order_qty[0] > 0 and cls._is_integral_frac(order_qty))
        for source in (st_obj, wire):
            if source.get("deals") is not None and not isinstance(source["deals"], list):
                source["deals"] = _slim_deals(source["deals"], st_obj)
        reported_avg = None
        different_averages = False
        for source in (wire, trade_obj, order_obj, st_obj):
            for name in ("quantity", "price", "order_quantity", "deal_quantity", "cancel_quantity", "avg_price"):
                raw = source.get(name)
                if raw is None:
                    continue
                parsed = cls._parse_nonneg_frac(raw)
                if parsed is None:
                    st_obj["invalid_numeric_fields"] = True
                elif name == "avg_price" and parsed[0] > 0:
                    if reported_avg and cls._cmp_frac(reported_avg, parsed) != 0:
                        different_averages = True
                    reported_avg = parsed

        raw_dq = st_obj.get("deal_quantity")
        if raw_dq is None:
            raw_dq = wire.get("deal_quantity")
        deal_qty_present = raw_dq is not None
        explicit_dq = cls._parse_nonneg_frac(raw_dq) if deal_qty_present else None

        # R11-11: inspect deals[] EVEN when explicit deal_quantity is present (mirrors C++ shioaji_deals.cpp!).
        st_deals, wire_deals = st_obj.get("deals"), wire.get("deals")
        deals = st_deals if st_deals is not None else wire_deals
        deals_present = isinstance(deals, list)
        if is_us and deals_present and wire_deals in (None, deals):
            synth_status, cleaned = cls._strip_us_synthetic_deals(deals, explicit_dq)
            if synth_status == "clean":
                deals = cleaned
                for source, rows in ((st_obj, st_deals), (wire, wire_deals)):
                    if rows is not None:
                        source["deals"] = list(cleaned)
            elif synth_status == "conflict":
                for source in (st_obj, wire):
                    source["deal_data_anomaly"] = source["deal_conflict"] = True
                deals = []  # No row of a contradictory list is counted.
        deals_ok = wire.get("deals") is None or isinstance(wire["deals"], list)
        deals_sum = (0, 0)
        has_unseq_deal = False
        has_unseq_dup = False
        has_deals = False
        norm_deals = []
        low = high = None
        unpriced = False
        if deals is None or (deals_present and not deals):
            pass
        elif deals_present:
            has_deals = True
            seen_seqs = {}
            for item in deals:
                if not isinstance(item, dict):
                    deals_ok = False
                    continue
                dseq, seqno = (str(v).strip() if v is not None else "" for v in (item.get("seq"), item.get("seqno")))
                if dseq and seqno and dseq != seqno:
                    deals_ok = False
                dseq = dseq or seqno
                px_raw = item.get("price")
                px_frac = cls._deal_decimal(px_raw)
                if item.get("invalid_numeric_fields") or (px_raw is not None and px_frac is None):
                    st_obj["invalid_numeric_fields"] = True
                    deals_ok = False
                px_pos = px_frac if (px_frac is not None and px_frac[0] > 0) else None
                q = cls._parse_nonneg_frac(item.get("quantity"))
                if q is None or q[0] <= 0 or q[1] > 8 or (not is_us and not cls._is_integral_frac(q)):
                    if dseq and px_pos is None:
                        unpriced = True
                    deals_ok = False
                    continue
                if px_pos:
                    if low is None or cls._cmp_frac(px_pos, low) < 0:
                        low = px_pos
                    if high is None or cls._cmp_frac(px_pos, high) > 0:
                        high = px_pos
                ts_norm = cls._norm_deal_ts_ms(item.get("ts"))
                if dseq:
                    p_idx = seen_seqs.get(dseq)
                    if p_idx is not None:
                        p_q, p_k, _, p_ts = norm_deals[p_idx]
                        conflict_px = p_k is not None and px_pos is not None and cls._cmp_frac(p_k, px_pos) != 0
                        if conflict_px and cls._cmp_frac(p_q, q) == 0:
                            st_obj["price_conflict"] = True
                        if (cls._cmp_frac(p_q, q) != 0 or conflict_px or
                                (p_ts is not None and ts_norm is not None and p_ts != ts_norm)):
                            deals_ok = False
                            continue
                        norm_deals[p_idx] = (p_q, p_k or px_pos, dseq, p_ts or ts_norm)
                        continue
                    seen_seqs[dseq] = len(norm_deals)
                norm_deals.append((q, px_pos, dseq, ts_norm))
                if not dseq:
                    has_unseq_deal = True
                deals_sum = cls._add_frac(deals_sum, q)
            if deals_ok:
                for i in range(len(norm_deals)):
                    for j in range(i + 1, len(norm_deals)):
                        a, b = norm_deals[i], norm_deals[j]
                        if a[2] and b[2]:
                            continue
                        if cls._cmp_frac(a[0], b[0]) != 0:
                            continue
                        px_ok = (a[1] is None) or (b[1] is None) or (cls._cmp_frac(a[1], b[1]) == 0)
                        ts_ok = (a[3] is None) or (b[3] is None) or (a[3] == b[3])
                        if px_ok and ts_ok:
                            has_unseq_dup = True
                            break
                    if has_unseq_dup:
                        break
        else:
            deals_ok = False

        # Keep broker units on the wire. Only the C++ lot adapter converts TW quantities to shares.
        priced_qty = gross = (0, 0)
        for qty, price, _, _ in norm_deals:
            if price is None:
                unpriced = True
            else:
                priced_qty = cls._add_frac(priced_qty, qty)
                gross = cls._add_frac(gross, (qty[0] * price[0], qty[1] + price[1]))
        if low is not None:
            st_obj["deal_min_price"] = wire["deal_min_price"] = cls._wire_frac(low)
            st_obj["deal_max_price"] = wire["deal_max_price"] = cls._wire_frac(high)
        if unpriced:
            st_obj["unpriced_deals_present"] = wire["unpriced_deals_present"] = True
            # A cumulative average can lag a sequenced execution. Keep it for diagnosis only.
            for source in (wire, trade_obj, order_obj, st_obj):
                if source.get("avg_price") is not None:
                    source["raw_avg_price"] = source.pop("avg_price")

        if any(src.get(k) for src in (wire, trade_obj, order_obj, st_obj)
               for k in ("malformed_deals", "invalid_numeric_fields", "deal_conflict", "deal_data_anomaly")):
            deals_ok = False

        # R19-02: keep the SDK's cumulative deal_quantity independent of validation. A bad
        # breakdown neither erases a proven fill nor supplies extra shares for reconciliation.
        excess = explicit_dq is not None and cls._cmp_frac(deals_sum, explicit_dq) > 0
        if (has_unseq_deal and excess) or (raw_dq is None and has_unseq_dup):
            deals_ok = False
        deal_qty = explicit_dq if raw_dq is not None else (0, 0)
        if deals_ok and (raw_dq is None or excess):
            deal_qty = deals_sum  # Distinct sequences may precede the cumulative field.

        raw_cq = st_obj.get("cancel_quantity")
        if raw_cq is None:
            raw_cq = wire.get("cancel_quantity")
        cancel_qty = (0, 0) if raw_cq is None else cls._parse_nonneg_frac(raw_cq)

        # Every state must conserve quantity. A working report need not cover the entire order.
        conserved = (shape_ok and deals_ok and deal_qty is not None and cancel_qty is not None and
                     (is_us or (cls._is_integral_frac(deal_qty) and cls._is_integral_frac(cancel_qty))) and
                     cls._cmp_frac(cls._add_frac(deal_qty, cancel_qty), order_qty) <= 0)
        partial_without_fill = False
        if deal_qty and deal_qty[0] > 0:
            # Never compare a partial breakdown or a lagging aggregate with a later fill total.
            complete = (conserved and not unpriced and not excess and
                        cls._cmp_frac(priced_qty, deal_qty) == 0)
            if different_averages or (reported_avg and complete and
                                      not cls._average_matches(reported_avg, gross, deal_qty, is_us)):
                st_obj["price_conflict"] = True
        else:
            for value in (orig_status, st_obj.get("status"), wire.get("raw_status"), st_obj.get("raw_status")):
                if status_token(value) in ("partfilled", "partiallyfilled"):
                    partial_without_fill = True
                    st_obj["unproven_working"] = wire["unproven_working"] = True
                    st_obj["status_detail"] = "partial_without_fill"
                    if not st_obj.get("raw_status"):
                        st_obj["raw_status"] = value
                    elif st_obj["raw_status"] != value:
                        wire["raw_status"] = value
                    break
        if st_obj.get("price_conflict"):
            wire["price_conflict"] = True
        if not conserved or (rejection and (has_deals or deal_qty[0] > 0)):
            st_obj["deal_data_anomaly"] = wire["deal_data_anomaly"] = True
        if wire.get("deal_data_anomaly"):
            st_obj["deal_conflict"] = wire["deal_conflict"] = True
            for source in (st_obj, wire):
                source.pop("priced_filled_qty", None)
            if not deals_ok:
                st_obj["malformed_deals"] = True
        else:
            st_obj["priced_filled_qty"] = wire["priced_filled_qty"] = cls._wire_frac(priced_qty)
        terms = _order_terms(order_obj, is_us)
        if terms is None or st_obj.get("identity_conflict"):
            st_obj["identity_conflict"] = wire["identity_conflict"] = True
        verified = not (unknown_cancel_like or wire.get("identity_conflict") or wire.get("deal_conflict") or wire.get("unverified_cancel")
                        or st_obj.get("unverified_cancel") or wire.get("cancel_evidence_conflict")
                        or st_obj.get("cancel_evidence_conflict"))
        if verified and terminal_cancel:
            verified = cls._cmp_frac(cls._add_frac(deal_qty, cancel_qty), order_qty) == 0
            if not verified and not is_us and compact in ("cancelled", "canceled"):
                # Zero remaining does not prove zero fills. Require a reported quantity or an empty execution list.
                stoq = cls._parse_nonneg_frac(st_obj.get("order_quantity"))
                verified = (terms[1] in ("IOC", "FOK") and (deal_qty_present or deals_present) and
                            deal_qty[0] == 0 and not has_deals and
                            not wire.get("deals") and cancel_qty[0] == 0 and stoq is not None and stoq[0] == 0)

        cancel_context = (pending_cancel or terminal_cancel or unknown_cancel_like or
                          cancel_qty is None or cancel_qty[0] > 0 or
                          any("cancel" in token or "expire" in token for token in
                              map(status_token, (st_obj.get("status"), st_obj.get("raw_status"), wire.get("raw_status")))) or
                          any(src.get("unverified_cancel") or src.get("cancel_evidence_conflict") or
                              src.get("cancel_dispatched") for src in (wire, st_obj)) or
                          (any(src.get("cancel_verified") is False for src in (wire, st_obj)) and
                           all(src.get("cancel_dispatched") is not False for src in (wire, st_obj))))
        if unpriced and terminal_cancel:
            verified = False
        if not verified and (cancel_context or wire.get("identity_conflict")):
            wire["unverified_cancel"] = True
            st_obj["unverified_cancel"] = True
        if wire.get("deal_conflict") or wire.get("price_conflict"):
            st_obj["unproven_working"] = wire["unproven_working"] = True
        if not verified or partial_without_fill or wire.get("price_conflict"):
            st_obj.setdefault("raw_status", orig_status)
            wire["status"] = st_obj["status"] = "Unknown"
            trade_obj["status"] = st_obj
            wire["trade"] = trade_obj
        return wire

    @classmethod
    def _trade_to_wire(cls, trade, is_us=None, *, sync=False, require_branch=True):
        slim = trade_to_slim_wire(trade)
        order = slim.get("order", {})
        status = slim.get("status", {})
        if is_us is None:
            is_us = _canonical_acct_type(order.get("account")) == "H"
        wire = {"order_id": order.get("id"), "seqno": order.get("seqno"), "ordno": order.get("ordno"), "trade": slim}
        if sync:
            acct = order.get("account", {})
            if (_canonical_acct_type(acct) not in ("H", "S") or not acct.get("account_id") or
                    (require_branch and not acct.get("broker_id"))):
                slim.setdefault("status", {})["identity_conflict"] = wire["identity_conflict"] = True
        for key in ("status", "status_code", "msg", "order_quantity", "deal_quantity", "cancel_quantity"):
            wire[key] = status.get(key)
        return cls._enforce_cancel_evidence_on_wire(wire, bool(is_us))

    def _register_callbacks(self, sess):
        """SDK callbacks -> events.  evt.tick / evt.bidask carry a REQUIRED top-level boolean `simtrade` (TWSE trial
        matching); an SDK quote without a usable flag is dropped (note_invalid_event), never sent as a real trade.
        Every datetime inside an event carries an explicit UTC offset (naive SDK values are Taipei: +08:00)."""
        api, sid, sc = sess.api, sess.sid, self.sc

        def on_order(state, msg):
            raw = getattr(state, "value", state)
            name = getattr(state, "name", str(state))
            is_deal = "DEAL" in str(raw).upper() or "Deal" in str(name)
            sc.emit("evt.trades" if is_deal else "evt.order",
                    {"session_id": sid, "state": to_wire(raw), "state_name": str(name), "event": to_wire(msg)})

        def on_tick(*args):
            try:
                tick = args[-1]
                flag = simtrade_flag(tick)
                if flag is None:
                    sc.note_invalid_event("evt.tick", "missing simtrade flag")
                    return
                sc.emit("evt.tick", {"session_id": sid, "region": "TW", "code": getattr(tick, "code", None),
                                     "intraday_odd": bool(getattr(tick, "intraday_odd", False)), "simtrade": flag,
                                     "tick": to_wire(tick), "recv_ns": time.time_ns()}, droppable=True)
            except Exception as exc:
                sc.note_invalid_event("evt.tick", "tw callback exception: %s: %s" % (type(exc).__name__, exc))

        def on_bidask(*args):
            try:
                ba = args[-1]
                flag = simtrade_flag(ba)
                if flag is None:
                    sc.note_invalid_event("evt.bidask", "missing simtrade flag")
                    return
                sc.emit("evt.bidask", {"session_id": sid, "region": "TW", "code": getattr(ba, "code", None),
                                       "intraday_odd": bool(getattr(ba, "intraday_odd", False)), "simtrade": flag,
                                       "bidask": to_wire(ba), "recv_ns": time.time_ns()}, droppable=True)
            except Exception as exc:
                sc.note_invalid_event("evt.bidask", "tw callback exception: %s: %s" % (type(exc).__name__, exc))

        def on_us_tick(*args):  # protocol 1.1: US has no TWSE trial matching -> an EXPLICIT simtrade:false
            try:
                tick = args[-1]
                wire = to_wire(tick, naive_suffix=US_NAIVE_TZ_SUFFIX)
                # V-09: Shioaji 1.8.0 UsTick.to_dict() omits top-level 'stale' and nests it under freshness.*!
                if isinstance(wire, dict):
                    fr = getattr(tick, "freshness", None)
                    fr_d = wire.get("freshness") if isinstance(wire.get("freshness"), dict) else {}
                    stale = bool(getattr(tick, "stale", False)) or bool(wire.get("stale", False))
                    stale = stale or bool(getattr(fr, "stale", False)) or bool(fr_d.get("stale", False))
                    if fr is not None and hasattr(fr, "is_realtime") and getattr(fr, "is_realtime") is False:
                        stale = True
                    if fr_d.get("is_realtime") is False:
                        stale = True
                    for attr, key in (("status", "status"), ("feed", "feed")):
                        v = getattr(fr, attr, None) if fr is not None else None
                        s = str(getattr(v, "value", v) or fr_d.get(key) or "").strip().lower()
                        if s and s != "realtime":
                            stale = True
                    wire["stale"] = stale
                    if "updates_last" not in wire and hasattr(tick, "updates_last"):
                        wire["updates_last"] = bool(getattr(tick, "updates_last"))
                sc.emit("evt.tick", {"session_id": sid, "region": "US", "code": getattr(tick, "code", None),
                                     "intraday_odd": False, "simtrade": False, "tick": wire, "recv_ns": time.time_ns()},
                        droppable=True)
            except Exception as exc:
                sc.note_invalid_event("evt.tick", "us callback exception: %s: %s" % (type(exc).__name__, exc))

        def on_us_bidask(*args):  # Shioaji 1.8.0 UsBidAsk: 1-level US best bid/ask (explicit simtrade:false)
            try:
                ba = args[-1]
                wire = to_wire(ba, naive_suffix=US_NAIVE_TZ_SUFFIX)
                if isinstance(wire, dict):
                    fr = getattr(ba, "freshness", None)
                    fr_d = wire.get("freshness") if isinstance(wire.get("freshness"), dict) else {}
                    stale = bool(getattr(ba, "stale", False)) or bool(wire.get("stale", False))
                    stale = stale or bool(getattr(fr, "stale", False)) or bool(fr_d.get("stale", False))
                    if fr is not None and hasattr(fr, "is_realtime") and getattr(fr, "is_realtime") is False:
                        stale = True
                    if fr_d.get("is_realtime") is False:
                        stale = True
                    for attr, key in (("status", "status"), ("feed", "feed")):
                        v = getattr(fr, attr, None) if fr is not None else None
                        s = str(getattr(v, "value", v) or fr_d.get(key) or "").strip().lower()
                        if s and s != "realtime":
                            stale = True
                    wire["stale"] = stale
                sc.emit("evt.bidask", {"session_id": sid, "login_id": sess.login_id,
                                       "region": "US", "code": getattr(ba, "code", None),
                                       "intraday_odd": False, "simtrade": False, "bidask": wire, "recv_ns": time.time_ns()},
                        droppable=True)
            except Exception as exc:
                sc.note_invalid_event("evt.bidask", "us callback exception: %s: %s" % (type(exc).__name__, exc))

        def on_us_halt(*args):
            try:
                halt = args[-1]
                scope = getattr(halt, "scope", None)
                exch = getattr(halt, "exchange", None)
                raw_h = getattr(halt, "is_halted", None)
                # H11: NEVER coerce missing/non-bool is_halted to False (send None so C++ fails closed to halted!)
                is_h = raw_h if isinstance(raw_h, bool) else None
                ev = {"session_id": sid, "login_id": sess.login_id, "region": "US",
                      "code": getattr(halt, "code", None),
                      "exchange": str(getattr(exch, "value", exch) or ""),
                      "scope": str(getattr(scope, "value", scope) or ""),
                      "is_halted": is_h, "recv_ns": time.time_ns()}
                seq_val = getattr(halt, "seq", None)
                if seq_val is not None:
                    ev["seq"] = to_wire(seq_val)
                sc.emit("evt.halt", ev)
            except Exception as exc:
                sc.note_invalid_event("evt.halt", "us callback exception: %s" % type(exc).__name__)

        # M4 P1-2: session events carry the login generation of the SDK object that raised them (`sess` is THIS
        # login's object; a forced re-login builds a new one), so a late session_down of an old login never takes
        # the fresh login down.  0 = not stamped yet (the C++ side then falls back to the session id only).
        def on_event(resp_code, event_code, info, event):
            sc.emit("evt.session", {"session_id": sid, "kind": "sdk_event", "resp_code": to_wire(resp_code),
                                    "event_code": to_wire(event_code), "info": str(info), "event": str(event),
                                    "login_id": sess.login_id})

        def on_session_down(*_args):
            sc.emit("evt.session", {"session_id": sid, "kind": "session_down", "login_id": sess.login_id})

        for setter, cb in (("set_order_callback", on_order), ("set_on_tick_stk_v1_callback", on_tick),
                           ("set_on_bidask_stk_v1_callback", on_bidask), ("set_event_callback", on_event),
                           ("set_session_down_callback", on_session_down)):
            fn = getattr(api, setter, None)
            if callable(fn):
                self._call(fn, cb)
        if sess.us_account is not None:  # US 複委託 streams: best effort (an older SDK simply has no US quotes)
            for setter, cb in (("set_on_tick_stk_us_v1_callback", on_us_tick),
                               ("set_on_bidask_stk_us_v1_callback", on_us_bidask),
                               ("set_on_halt_stk_us_v1_callback", on_us_halt)):
                fn = getattr(api, setter, None)
                if callable(fn):
                    try:
                        fn(cb)
                    except Exception as exc:
                        sc.log("warn", "%s failed: %s: %s" % (setter, type(exc).__name__, exc))
            halt_sub = getattr(api, "subscribe_halt_stk_us", None)
            if callable(halt_sub):
                try:
                    halt_sub()
                except Exception as exc:
                    sc.log("warn", "subscribe_halt_stk_us failed: %s: %s" % (type(exc).__name__, exc))

    # ---- session.* ----
    def session_open(self, params):
        """Opens (or reuses) the session of sha256(api_key|simulation).  M3 P1-3: `force: true` logs a cached
        session out and in again even while it is shared (TW + US brokers, refcount 2) - optionally only when its
        login_id still equals `expect_login_id` (compare-and-swap: of two brokers recovering the same dead login,
        the first re-logs in and the second reuses that fresh login instead of logging in a second time)."""
        api_key, secret_key, simulation, sid = validate_session_open(self.sc, params)
        force = p_bool(params, "force", False)
        expect = p_int(params, "expect_login_id", required=False, minimum=1, maximum=2 ** 62)
        with self.lock:
            existing = self.sessions.get(sid)
            if existing is None and len(self.sessions) >= self.sc.options["max_sessions"]:
                raise RpcError(SESSION_LIMIT, "max %d sessions per sidecar" % self.sc.options["max_sessions"])
            relogin = existing is not None and force and (expect is None or expect == existing.login_id)
            if relogin:
                self._relogging.add(sid)
                self.sessions.pop(sid, None)  # nobody can pick up the dead login while we replace it
        if existing is not None and not relogin:
            return {"session_id": sid, "reused": True, "relogin": False, "login_id": existing.login_id,
                    "simulation": simulation, "accounts": [_account_wire(a) for a in (existing.accounts or [])],
                    "stock_account": _account_wire(existing.stock_account), "us_account": _account_wire(existing.us_account)}
        try:
            if relogin:
                # V-P1-13: drain in-flight order-lane mutations BEFORE logging out the shared Solace session.
                if not existing.drain(15.0):
                    self.sc.log("warn", "forced re-login: timed out waiting for in-flight mutations on %s" % sid[:12])
                try:
                    self._call(self._logout, existing)
                except Exception as exc:  # the old login is dead anyway: a failed logout never blocks the new one
                    self.sc.log("warn", "forced re-login: logout of the old session failed: %s" % type(exc).__name__)
            ca_path = p_str(params, "ca_path", required=False, max_len=1024) if params.get("ca_path") else ""
            ca_passwd = p_str(params, "ca_passwd", required=False, max_len=256) if params.get("ca_path") else ""
            person_id = p_str(params, "person_id", required=False, max_len=32) if params.get("ca_path") else ""
            session_secrets = (api_key, secret_key, ca_path, ca_passwd, person_id)
            old_login_id = existing.login_id if (relogin and existing is not None) else 0
            def _notify_relogin_down():
                if relogin:
                    # D05-P1-5: old shared session was popped/logged out; notify sibling market immediately!
                    self.sc.emit("evt.session", {"session_id": sid, "kind": "session_down",
                                                 "reason": "relogin_failed", "login_id": old_login_id})
            sj = self._sdk()
            try:
                api = self._call(sj.Shioaji, simulation=simulation)
                accounts = self._call(api.login, api_key=api_key, secret_key=secret_key,
                                      subscribe_trade=p_bool(params, "subscribe_trade", True))
            except RpcError as exc:
                _notify_relogin_down()
                raise RpcError(exc.code, sanitize_sdk_error(exc.message, session_secrets), exc.data)
            except Exception:
                _notify_relogin_down()
                raise
            sess = _Session(sid, api, simulation, accounts, find_us_account(api, accounts))
            try:
                if ca_path:
                    ok = self._call(api.activate_ca, ca_path=ca_path, ca_passwd=ca_passwd, person_id=person_id)
                    if ok is False:
                        raise RpcError(CA_ACTIVATION_FAILED, "activate_ca returned False")
                if p_bool(params, "fetch_contracts", True):
                    self._call(api.fetch_contracts, contract_download=True,
                               contracts_timeout=p_int(params, "contracts_timeout_ms", required=False, minimum=1000,
                                                       maximum=300000, default=30000))
                self._register_callbacks(sess)
            except RpcError as exc:
                try:
                    api.logout()
                except Exception:
                    pass
                _notify_relogin_down()
                raise RpcError(exc.code, sanitize_sdk_error(exc.message, session_secrets), exc.data)
            except Exception:
                try:
                    api.logout()
                except Exception:
                    pass
                _notify_relogin_down()
                raise
            with self.lock:
                self._login_seq += 1
                sess.login_id = self._login_seq
                self.sessions[sid] = sess
                self._relogging.discard(sid)
        finally:
            if relogin:
                with self.lock:
                    self._relogging.discard(sid)
        if hasattr(gc, "unfreeze"):
            gc.unfreeze()  # prevent repeated relogin cycles from leaking frozen SDK objects
        gc.collect()
        gc.freeze()  # long-lived SDK objects -> permanent generation: no GC pauses on the tick path
        self.sc.emit("evt.session", {"session_id": sid, "kind": "relogin" if relogin else "opened",
                                     "simulation": simulation, "login_id": sess.login_id,
                                     "stock_account": _account_wire(sess.stock_account),
                                     "us_account": _account_wire(sess.us_account)})
        return {"session_id": sid, "reused": False, "relogin": relogin, "login_id": sess.login_id,
                "simulation": simulation, "accounts": [_account_wire(a) for a in (accounts or [])],
                "stock_account": _account_wire(sess.stock_account), "us_account": _account_wire(sess.us_account)}

    def _logout(self, sess):
        try:
            sess.api.logout()
        finally:
            self.sc.emit("evt.session", {"session_id": sess.sid, "kind": "closed", "login_id": sess.login_id})

    def session_close(self, params):
        sess = self._session(params)
        expect = p_int(params, "expect_login_id", required=False, minimum=0)
        with self.lock:
            cur = self.sessions.get(sess.sid)
            if cur is None or (expect is not None and expect > 0 and cur.login_id != expect):
                return {"ok": True, "session_id": sess.sid, "skipped": True,
                        "login_id": cur.login_id if cur is not None else 0}
            self.sessions.pop(sess.sid, None)
        if not sess.drain(15.0):
            self.sc.log("warn", "session_close: timed out waiting for in-flight mutations on %s" % sess.sid[:12])
        self._call(self._logout, sess)
        return {"ok": True, "session_id": sess.sid}

    def close_all(self):
        with self.lock:
            sessions = list(self.sessions.values())
            self.sessions.clear()
        for sess in sessions:
            try:
                self._logout(sess)
            except Exception as exc:
                sys.stderr.write("[sidecar] logout %s failed: %s\n" % (sess.sid[:12], exc))

    def session_usage(self, params):
        sess = self._session(params)
        t_kw = {"timeout": 8000} if accepts_kwarg(sess.api.usage, "timeout") else {}
        u = self._call(sess.api.usage, **t_kw)
        return {k: to_wire(getattr(u, k, None)) for k in ("connections", "bytes", "limit_bytes", "remaining_bytes")}

    def session_ca_expiry(self, params):
        sess = self._session(params)
        person_id = p_str(params, "person_id", required=False, max_len=32) or \
            getattr(sess.stock_account, "person_id", None)
        if not person_id:
            raise RpcError(INVALID_PARAMS, "person_id unknown (no stock account); pass person_id")
        t_kw = {"timeout": 8000} if accepts_kwarg(sess.api.get_ca_expiretime, "timeout") else {}
        return {"expires_at": to_wire(self._call(sess.api.get_ca_expiretime, person_id, **t_kw))}

    # ---- contract.* ----
    def contract_fetch(self, params):
        sess = self._session(params)
        self._call(sess.api.fetch_contracts, contract_download=True,
                   contracts_timeout=p_int(params, "timeout_ms", required=False, minimum=1000, maximum=300000,
                                           default=30000))
        status = getattr(getattr(sess.api, "Contracts", None), "status", None)
        return {"ok": True, "status": to_wire(status)}

    def contract_get(self, params):
        sess = self._session(params)
        return {"contract": to_wire(self._contract(sess, p_str(params, "code", max_len=16), p_region(params)))}

    def contract_info(self, params):
        sess = self._session(params)
        code = p_str(params, "code", max_len=16)
        v2 = getattr(sess.api, "contracts", None)
        getter = getattr(v2, "get", None) if v2 is not None else None
        info_fn = getattr(v2, "info", None) if v2 is not None else None
        if not (callable(getter) and callable(info_fn)):
            raise RpcError(SDK_UNAVAILABLE, "SDK has no v2 contracts.get/info (StockInfo needs Shioaji >= 1.8)")
        base = self._call(getter, code, region="TW", security_type="STK")
        if base is None:
            raise RpcError(CONTRACT_NOT_FOUND, "contract '%s' not found" % code)
        return {"stock_info": to_wire(self._call(info_fn, base))}

    # ---- quote.* ----
    def _quote_args(self, params):
        code = p_str(params, "code", max_len=16)
        quote_type = p_str(params, "quote_type", required=False, choices=QUOTE_TYPES, default="tick")
        intraday_odd = p_bool(params, "intraday_odd", False)
        region = p_region(params)
        if region == "US" and intraday_odd:
            raise RpcError(INVALID_PARAMS, "US quotes do not support intraday_odd")
        return code, quote_type, intraday_odd, region

    def _subscribe(self, params, subscribe):
        sess = self._session(params)
        code, quote_type, intraday_odd, region = self._quote_args(params)
        contract = self._contract(sess, code, region)
        sj = self._sdk()
        qt_enum = getattr(sj, "QuoteType", None)
        qt_val = getattr(qt_enum, "BidAsk" if quote_type == "bidask" else "Tick", quote_type) if qt_enum is not None else quote_type
        version = getattr(getattr(sj, "QuoteVersion", None), "v1", None)
        fn = sess.api.subscribe if subscribe else sess.api.unsubscribe
        kwargs = {"quote_type": qt_val}
        if region == "TW":
            kwargs["intraday_odd"] = intraday_odd
        if version is not None:
            kwargs["version"] = version
        self._call(fn, contract, **kwargs)
        key = (region, code, quote_type, intraday_odd)
        with sess.lock:
            (sess.subscriptions.add if subscribe else sess.subscriptions.discard)(key)
        return {"ok": True, "code": code, "quote_type": quote_type, "intraday_odd": intraday_odd, "region": region}

    def quote_subscribe(self, params):
        return self._subscribe(params, True)

    def quote_unsubscribe(self, params):
        return self._subscribe(params, False)

    def quote_snapshots(self, params):
        """`missing` only lists unknown contracts. snapshot_issues describes resolved symbols without
        a unique snapshot, including the duplicate subset. malformed_count counts unidentifiable rows."""
        sess = self._session(params)
        region = p_region(params)
        skip_missing = p_bool(params, "skip_missing", False)
        contracts, missing, requested = [], [], set()
        def norm_code(code):
            return code.strip().upper() if region == "US" else self._norm_sym(code)
        for code in p_codes(params):
            try:
                contracts.append(self._contract(sess, code, region))
                requested.add(norm_code(code))
            except RpcError as exc:
                if not skip_missing or exc.code != CONTRACT_NOT_FOUND:
                    raise
                missing.append(code)
        extra = {"missing": missing} if skip_missing else {}
        rows = []
        if contracts:
            snaps = self._call(sess.api.snapshots, contracts,
                               timeout=p_int(params, "timeout_ms", required=False, minimum=1, maximum=120000,
                                             default=30000))
            if isinstance(snaps, (dict, str, bytes, bytearray)):
                raise RpcError(SDK_ERROR, "snapshots response is not an array")
            if region == "US":  # US snapshots already carry a true epoch
                rows = to_wire(self._call(list, snaps or []), naive_suffix=US_NAIVE_TZ_SUFFIX)
            else:
                rows = self._call(snapshots_to_wire, snaps)
        # D12-F4: quarantine every copy of an ambiguous symbol, preserving clean rows in wire order.
        if len(requested) == 1 and len(rows) > 1:
            raise RpcError(SDK_ERROR, "multiple snapshots for single code")
        unique = {}
        malformed = 0
        for row in rows:
            code = row.get("code") if isinstance(row, dict) else None
            key = norm_code(code) if isinstance(code, str) else ""
            if not key and len(requested) > 1:
                malformed += 1
                continue
            if not key or key not in requested:
                raise RpcError(SDK_ERROR, "missing or foreign snapshot code")
            unique[key] = None if key in unique else row
        absent = sorted(key for key in requested if unique.get(key) is None)
        duplicates = sorted(key for key, row in unique.items() if row is None)
        issues = dict(missing_count=len(absent), duplicate_count=len(duplicates), malformed_count=malformed,
                      missing_codes=absent, duplicate_codes=duplicates)
        return dict(extra, snapshots=[row for row in unique.values() if row is not None], snapshot_issues=issues)

    # ---- order.* ----
    def _mutate_session(self, sess, fn, *args, **kwargs):
        try:
            return self._mutate(fn, *args, **kwargs)
        except RpcError as exc:
            # A concurrent drain invalidates any claim that the SDK failed before dispatch.
            if sess.draining:
                data = dict(exc.data) if isinstance(exc.data, dict) else {}
                data["outcome_unknown"] = True
                data["retryable"] = False
                raise RpcError(exc.code, exc.message, data)
            raise

    @classmethod
    def _place_echo_matches(cls, trade, expected, is_us):
        order = trade.get("order", {})
        code = trade.get("contract", {}).get("code")
        qty = cls._parse_nonneg_frac(order.get("quantity"))
        terms = _order_terms(order, is_us)
        if terms is None or not isinstance(code, str) or not qty:
            return False
        symbol = code.strip().upper() if is_us else cls._norm_sym(code)
        want = expected["code"].strip().upper() if is_us else cls._norm_sym(expected["code"])
        if not is_us and _tw_lot_multiplier(order.get("order_lot")) != _tw_lot_multiplier(expected["order_lot"]):
            return False
        kind, tif = terms
        return (symbol == want and cls._norm_action(order.get("action")) == cls._norm_action(expected["action"])
                and cls._cmp_frac(qty, (expected["quantity"], 0)) == 0
                and (kind is None or kind == expected["price_type"])
                and (tif is None or tif == expected["time_in_force"]))

    def order_place(self, params):
        sess = self._session(params)
        kind = p_account(params)
        sj = self._sdk()
        order_cls = getattr(sj, "StockOrder", None) or getattr(sj, "Order")
        sess.begin_mutation()
        try:
            if kind == "us":  # protocol 1.1: US 複委託 whole-share order on the H account
                o = validate_us_order_params(params)
                contract = self._contract(sess, o["code"], "US")
                kwargs = {"action": o["action"], "price": o["price"], "quantity": o["quantity"],
                          "price_type": o["price_type"], "time_in_force": o["time_in_force"],
                          "account": self._account(sess, "us")}
                if accepts_kwarg(order_cls, "currency"):
                    kwargs["currency"] = "USD"
                elif not sess.simulation:
                    raise RpcError(
                        -32020,
                        "Shioaji SDK StockOrder does not accept explicit currency='USD' on live H order",
                        {"outcome_unknown": False, "exc_type": "ShioajiValueError", "exc_mro": ["ShioajiValueError"]},
                    )
            else:
                o = validate_order_params(params)
                contract = self._contract(sess, o["code"])
                kwargs = {"action": o["action"], "price": o["price"], "quantity": o["quantity"],
                          "price_type": o["price_type"], "time_in_force": o["time_in_force"], "order_lot": o["order_lot"],
                          "order_cond": o["order_cond"], "daytrade_short": o["daytrade_short"],
                          "account": self._account(sess)}
            # M4 P2-12: the optional order tag only for TW orders when given AND the SDK's order class knows the field
            # (Shioaji 1.8.0 rejects custom_field on US IntlAccount orders with ValueError)
            if kind != "us" and o["custom_field"] is not None and accepts_kwarg(order_cls, "custom_field"):
                kwargs["custom_field"] = o["custom_field"]
            order = self._mutate_session(sess, order_cls, **kwargs)
            kill_fn = getattr(self.sc, "is_kill_active", None)
            if callable(kill_fn) and kill_fn(kind):
                raise RpcError(KILL_SWITCH, "全域急停（Kill Switch）已啟動，已於送出前攔截", self.sc.kill_error_data())
            trade = self._mutate_session(sess, sess.api.place_order, contract, order, timeout=o["timeout_ms"])
            try:
                wire = self._trade_to_wire(trade, is_us=(kind == "us"))
                if not self._place_echo_matches(wire["trade"], o, kind == "us"):
                    # Already dispatched. Preserve the id and original evidence for the next sync, even on rejection.
                    status = wire["trade"].setdefault("status", {})
                    status.setdefault("raw_status", wire.get("status"))
                    status["identity_conflict"] = wire["identity_conflict"] = True
                    status["unverified_cancel"] = wire["unverified_cancel"] = True
                    status["status"] = wire["status"] = "Unknown"
                return wire
            except Exception as exc:
                # Conversion runs after place_order returned. No failure here can prove non-delivery.
                err = exc if isinstance(exc, RpcError) else sdk_error(exc, mutation=True)
                err.data = dict(err.data or {}, outcome_unknown=True, retryable=False)
                raise err
        finally:
            sess.end_mutation()

    @staticmethod
    def _norm_sym(sym):
        s = str(sym or "").strip().upper()
        for suf in (".TWO", ".TW"):
            if s.endswith(suf) and len(s) > len(suf):
                s = s[:-len(suf)]
        return s

    @staticmethod
    def _days_from_civil(y, m, d):
        y -= 1 if m <= 2 else 0
        era = (y if y >= 0 else y - 399) // 400
        yoe = y - era * 400
        doy = (153 * (m + (-3 if m > 2 else 9)) + 2) // 5 + d - 1
        doe = yoe * 365 + yoe // 4 - yoe // 100 + doy
        return era * 146097 + doe - 719468

    @staticmethod
    def _civil_from_days(z):
        z += 719468
        era = (z if z >= 0 else z - 146096) // 146097
        doe = z - era * 146097
        yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
        y = yoe + era * 400
        doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
        mp = (5 * doy + 2) // 153
        d = doy - (153 * mp + 2) // 5 + 1
        m = mp + (3 if mp < 10 else -9)
        y += 1 if m <= 2 else 0
        return y, m, d

    @staticmethod
    def _is_valid_civil_date(y, mo, d):
        if y < 1900 or y > 2200 or mo < 1 or mo > 12 or d < 1:
            return False
        leap = (y % 4 == 0 and y % 100 != 0) or (y % 400 == 0)
        mdays = (0, 31, 29 if leap else 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31)
        return d <= mdays[mo]

    @classmethod
    def _exchange_date_str(cls, dt_val, is_us):
        if dt_val is None:
            return ""
        iso = getattr(dt_val, "isoformat", None)
        raw = _iso_with_zone(dt_val, iso(), SDK_NAIVE_TZ_SUFFIX) if callable(iso) else str(dt_val).strip()
        raw = raw.strip().replace("/", "-")
        if not raw:
            return ""
        if len(raw) == 8:
            return cls._norm_trade_date_fallback(raw)
        if not raw.isascii() or len(raw) < 10 or not (raw[:4] + raw[5:7] + raw[8:10]).isdigit():
            return ""
        if len(raw) == 10 and raw[4] == "-" and raw[7] == "-":
            try:
                y, mo, d = int(raw[0:4]), int(raw[5:7]), int(raw[8:10])
            except Exception:
                return ""
            return ("%04d-%02d-%02d" % (y, mo, d)) if cls._is_valid_civil_date(y, mo, d) else ""
        utc_ms = cls._iso_epoch_ms(raw)
        return cls._exchange_day_from_epoch(utc_ms // 1000, is_us) if utc_ms is not None else ""

    @classmethod
    def _iso_epoch_ms(cls, raw, require_zone=False):
        if (len(raw) < 16 or not raw.isascii() or raw[4] != "-" or raw[7] != "-" or
                not (raw[:4] + raw[5:7] + raw[8:10]).isdigit() or raw[10] not in ("T", "t", " ")):
            return None
        if raw[13] != ":" or not (raw[11:13] + raw[14:16]).isdigit():
            return None
        try:
            y, mo, d = int(raw[0:4]), int(raw[5:7]), int(raw[8:10])
            hh, mm = int(raw[11:13]), int(raw[14:16])
            pos = 16
            ss = 0
            millis = 0
            if pos + 3 <= len(raw) and raw[pos] == ":":
                if not raw[pos + 1:pos + 3].isdigit():
                    return None
                ss = int(raw[pos + 1:pos + 3])
                pos += 3
            if (not cls._is_valid_civil_date(y, mo, d)) or not (0 <= hh <= 23 and 0 <= mm <= 59 and 0 <= ss <= 59):
                return None
            if pos < len(raw) and raw[pos] == ".":
                if pos == 16:
                    return None
                pos += 1
                start = pos
                while pos < len(raw) and raw[pos].isdigit():
                    pos += 1
                if not 1 <= pos - start <= 9:
                    return None
                millis = int((raw[start:pos] + "000")[:3])
            tz = raw[pos:].strip()
            if len(tz) == 3 and tz[0] in ("+", "-") and tz[1:].isdigit():
                tz += ":00"
            if not tz:
                if require_zone:
                    return None
                off_sec = 8 * 3600  # Shioaji naive timestamps are Taipei UTC+8
            elif tz in ("Z", "z"):
                off_sec = 0
            elif tz[0] in ("+", "-") and ((len(tz) == 5 and tz[1:].isdigit()) or
                                           (len(tz) == 6 and tz[3] == ":" and (tz[1:3] + tz[4:]).isdigit())):
                sign = 1 if tz[0] == "+" else -1
                th = int(tz[1:3])
                tm = int(tz[4:6]) if (len(tz) >= 6 and tz[3] == ":") else int(tz[3:5])
                if not (0 <= th <= 23 and 0 <= tm <= 59):
                    return None
                off_sec = sign * (th * 3600 + tm * 60)
            else:
                return None
            utc_sec = cls._days_from_civil(y, mo, d) * 86400 + hh * 3600 + mm * 60 + ss - off_sec
        except ValueError:
            return None
        return utc_sec * 1000 + millis

    @classmethod
    def _exchange_day_from_epoch(cls, utc_sec, is_us):
        if not is_us:
            ly, lm, ld = cls._civil_from_days((utc_sec + 8 * 3600) // 86400)
            return "%04d-%02d-%02d" % (ly, lm, ld)
        uy, _, _ = cls._civil_from_days(utc_sec // 86400)
        mar1 = cls._days_from_civil(uy, 3, 1)
        dst_start = (mar1 + ((7 - ((mar1 + 4) % 7)) % 7) + 7) * 86400 + 7 * 3600
        nov1 = cls._days_from_civil(uy, 11, 1)
        dst_end = (nov1 + ((7 - ((nov1 + 4) % 7)) % 7)) * 86400 + 6 * 3600
        ny_off = -4 * 3600 if (dst_start <= utc_sec < dst_end) else -5 * 3600
        ly, lm, ld = cls._civil_from_days((utc_sec + ny_off) // 86400)
        return "%04d-%02d-%02d" % (ly, lm, ld)

    @staticmethod
    def _norm_acct_type(acct):
        return _canonical_acct_type(acct)

    @staticmethod
    def _norm_action(act):
        val = getattr(act, "value", act)
        s = str(val or "").rsplit(".", 1)[-1].strip().upper()
        if s in ("BUY", "B"):
            return "BUY"
        if s in ("SELL", "S"):
            return "SELL"
        return s

    @classmethod
    def _norm_trade_date_fallback(cls, val):
        if val is None:
            return ""
        s = str(val).strip().replace("/", "-")
        if not s.isascii():
            return ""
        if len(s) == 10 and s[4] == "-" and s[7] == "-" and s[0:4].isdigit() and s[5:7].isdigit() and s[8:10].isdigit():
            y, mo, d = int(s[0:4]), int(s[5:7]), int(s[8:10])
            return ("%04d-%02d-%02d" % (y, mo, d)) if cls._is_valid_civil_date(y, mo, d) else ""
        if len(s) == 8 and s.isdigit():
            y, mo, d = int(s[0:4]), int(s[4:6]), int(s[6:8])
            return ("%04d-%02d-%02d" % (y, mo, d)) if cls._is_valid_civil_date(y, mo, d) else ""
        return ""

    @classmethod
    def _trade_exchange_day(cls, order, status, is_us):
        """None means invalid or contradictory evidence. An empty string means no evidence."""
        day = ""
        for obj, key in ((status, "order_datetime"), (status, "order_ts"),
                         (order, "trade_date"), (status, "canonical_trade_date")):
            try:
                raw = _field_of(obj, key, strict=True)
            except Exception as exc:
                _raise_if_session_invalid(exc)
                return None
            if raw is _ABSENT or raw is None or (isinstance(raw, str) and not raw.strip()):
                continue
            if key == "order_datetime":
                parsed = cls._exchange_date_str(raw, is_us)
            elif key == "order_ts":
                seconds = str(raw).strip()
                if len(seconds) != 10 or not seconds.isascii() or not seconds.isdigit():
                    return None
                if not 1_000_000_000 <= int(seconds) <= 4_102_444_800:
                    return None
                parsed = cls._exchange_day_from_epoch(int(seconds), is_us)
            else:
                parsed = cls._norm_trade_date_fallback(raw)
            if not parsed or (day and day != parsed):
                return None
            day = parsed
        return day

    def _find_trade(self, sess, order_id, call, want_acct=None, expected=None, final_check=True, is_us=None):
        expected = expected or {}
        owner = _account_key(want_acct)
        us = bool(is_us) if is_us is not None else (owner is not None and owner[0] == "H")
        exp_sym = self._norm_sym(expected.get("symbol"))
        exp_act = self._norm_action(expected.get("action"))
        qty = expected.get("quantity")
        exp_qty = self._parse_nonneg_frac(qty) if qty is not None else None
        hints = [expected.get("order_date"), expected.get("alt_order_date")]
        if isinstance(expected.get("order_dates"), (list, tuple)):
            hints.extend(expected["order_dates"])
        exp_dates = {self._norm_trade_date_fallback(v) for v in hints if v}
        unproven = (not owner or owner[0] != ("H" if us else "S") or "" in exp_dates or
                    (qty is not None and (exp_qty is None or exp_qty[0] <= 0)))
        seen_id = False
        narrowed = []
        for trade in call(sess.api.list_trades) or []:
            order = _field_of(trade, "order")
            if _field_of(order, "id") != order_id:
                continue
            seen_id = True
            key = _account_key(_field_of(order, "account"))
            if key is None:
                unproven = True
                continue
            if key != owner:
                continue  # another positively identified account
            try:
                day = self._trade_exchange_day(order, _field_of(trade, "status", strict=True), us)
            except Exception as exc:
                _raise_if_session_invalid(exc)
                day = None
            if day and exp_dates and day not in exp_dates:
                continue
            mult = 1 if us else _tw_lot_multiplier(_field_of(order, "order_lot"))
            q = self._parse_nonneg_frac(_field_of(order, "quantity"))
            action = self._norm_action(_field_of(order, "action"))
            symbol = _field_of(_field_of(trade, "contract"), "code")
            if (day is None or (exp_dates and not day) or mult is None or not q or q[0] <= 0 or
                    (not us and not self._is_integral_frac(q)) or action not in ("BUY", "SELL") or
                    not isinstance(symbol, str) or not symbol.strip()):
                unproven = True
                continue
            if exp_sym and self._norm_sym(symbol) != exp_sym:
                continue
            if exp_act and action != exp_act:
                continue
            if exp_qty is not None and self._cmp_frac((q[0] * mult, q[1]), exp_qty) != 0:
                continue
            narrowed.append(trade)
        if len(narrowed) == 1 and not unproven:
            return narrowed[0]
        if not final_check or not seen_id:
            return None
        raise RpcError(ORDER_NOT_FOUND, "無法唯一確認委託 %s 的帳戶、交易日、標的、方向或股數，已停止撤單" % order_id,
                       {"outcome_unknown": False, "cancel_dispatched": False, "ambiguous": True})

    def order_cancel(self, params):
        t0 = time.monotonic()
        entered = attempted = dispatched = False
        before = None

        def snapshot_fills():
            wire = self._trade_to_wire(trade, is_us=is_us)
            qty = self._parse_nonneg_frac(wire.get("deal_quantity"))
            if (qty and qty[0]) or wire["trade"].get("status", {}).get("deals") or wire.get("deal_conflict"):
                return wire
            return None

        def preserve_error_evidence(data):
            # The SDK may have updated the live object before raising. Read it locally, without retrying the call.
            if before is not None:
                data["cancel_evidence"] = before
            if not attempted:
                return
            try:
                after = snapshot_fills()
            except Exception as exc:
                err = exc if isinstance(exc, RpcError) else sdk_error(exc, mutation=True)
                if isinstance(err.data, dict) and err.data.get("session_invalid"):
                    data["session_invalid"] = True
                return
            if after is not None and after != before:
                if before is not None:
                    after["cancel_evidence"] = before
                data["cancel_evidence"] = after

        try:
            sess = self._session(params)
            order_id = p_str(params, "order_id", max_len=64)
            timeout_ms = p_int(params, "timeout_ms", required=False, minimum=1, maximum=120000, default=22000)
            kind = p_account(params)
            is_us = kind == "us"
            account = self._account(sess, kind)
            expected = {k: params.get(k) for k in ("symbol", "action", "quantity", "order_date",
                                                   "alt_order_date", "order_dates")}
            sess.begin_mutation()
            entered = True
            call_mut = lambda fn, *a, **kw: self._mutate_session(sess, fn, *a, **kw)
            trade = self._find_trade(sess, order_id, call_mut, account, expected, final_check=False, is_us=is_us)
            if trade is None:
                elapsed_ms = int(max(0.0, (time.monotonic() - t0) * 1000.0))
                rem_ms = timeout_ms - elapsed_ms
                if rem_ms < 500:
                    raise RpcError(QUEUE_EXPIRED, "cancel timeout budget exhausted before update_status",
                                   {"outcome_unknown": False})
                upd_kw = {"timeout": min(rem_ms, 8000)} if accepts_kwarg(sess.api.update_status, "timeout") else {}
                self._mutate_session(sess, sess.api.update_status, account, **upd_kw)
                trade = self._find_trade(sess, order_id, call_mut, account, expected, final_check=True, is_us=is_us)
            if trade is None:
                raise RpcError(ORDER_NOT_FOUND, "order '%s' not found" % order_id)
            # Shioaji Trade and DealsView are live objects. Freeze execution evidence before cancel_order
            # can mutate the same object, even if the request subsequently times out.
            try:
                before = snapshot_fills()
            except Exception as exc:
                _raise_if_session_invalid(exc)
            # V-P1-14 + V-P1-18: subtract pre-cancel lookup elapsed time; abort (NotSentPreSdk) if < 500ms left!
            elapsed_ms = int(max(0.0, (time.monotonic() - t0) * 1000.0))
            rem_timeout_ms = timeout_ms - elapsed_ms
            if rem_timeout_ms < 500:
                raise RpcError(QUEUE_EXPIRED, "cancel timeout budget exhausted before cancel_order",
                               {"outcome_unknown": False})
            cancel = sess.api.cancel_order
            attempted = True
            result = self._mutate_session(sess, cancel, trade, timeout=rem_timeout_ms)
            dispatched = True
            wire = self._trade_to_wire(result if result is not None else trade, is_us=is_us)
            wire["cancel_dispatched"] = True
            if wire.get("deal_conflict"):
                wire["trade"]["status"]["unverified_cancel"] = wire["unverified_cancel"] = True
            if before is not None:
                wire["cancel_evidence"] = before
            return wire
        except RpcError as exc:
            data = mutation_error_data(exc.code, exc.data)
            preserve_error_evidence(data)
            if dispatched:
                data.update(outcome_unknown=True, cancel_dispatched=True, retryable=False)
            elif not attempted or not data["outcome_unknown"]:
                data.update(outcome_unknown=False, cancel_dispatched=False, retryable=False)
            exc.data = data
            raise
        except Exception as exc:
            err = sdk_error(exc, mutation=attempted)
            data = dict(err.data, outcome_unknown=attempted, retryable=False)
            preserve_error_evidence(data)
            if not attempted or dispatched:
                data["cancel_dispatched"] = dispatched
            if data.get("session_invalid"):
                raise RpcError(err.code, err.message, data) from exc
            raise RpcError(INTERNAL_ERROR, "cancel trade lookup or response conversion failed", data) from exc
        finally:
            if entered:
                sess.end_mutation()

    def order_sync(self, params):
        sess = self._session(params)
        timeout_ms = p_int(params, "timeout_ms", required=False, minimum=1000, maximum=18000, default=15000)
        upd_kw = {"timeout": timeout_ms} if accepts_kwarg(sess.api.update_status, "timeout") else {}
        account = self._account(sess, p_account(params))
        self._call(sess.api.update_status, account, **upd_kw)
        branch = _field_of(account, "broker_id")
        require_branch = not sess.simulation or (isinstance(branch, str) and bool(branch.strip()))
        rows = self._call(sess.api.list_trades)
        if rows is None or isinstance(rows, (str, bytes, dict)):
            return {"trades": [], "has_incomplete_batch": True}
        trades = []
        try:
            for row in rows:
                try:
                    trades.append(self._trade_to_wire(row, sync=True, require_branch=require_branch))
                except Exception as exc:
                    _raise_if_session_invalid(exc)
                    oid = _field_of(_field_of(row, "order"), "id")
                    trades.append({"identity_conflict": True, "order_id": oid if type(oid) in (str, int) else None})
        except Exception as exc:
            _raise_if_session_invalid(exc)
            # An interrupted SDK iterator cannot prove that missing orders vanished.
            return {"trades": trades, "has_incomplete_batch": True}
        return {"trades": trades}

    def stock_reserve(self, params):
        sess = self._session(params)
        if p_account(params) != "stock":
            raise RpcError(INVALID_PARAMS, "stock.reserve (處置股預收券) exists for the TW stock account only")
        timeout_ms = p_int(params, "timeout_ms", required=False, minimum=500, maximum=15000, default=8000)
        sess.begin_mutation()
        try:
            contract = self._contract(sess, p_str(params, "code", max_len=16))
            share = p_int(params, "share", minimum=1, maximum=10000000)
            res_kw = {"account": self._account(sess)}
            if accepts_kwarg(sess.api.reserve_stock, "timeout"):
                res_kw["timeout"] = timeout_ms
            kill_fn = getattr(self.sc, "is_kill_active", None)
            if callable(kill_fn) and kill_fn("stock"):
                raise RpcError(KILL_SWITCH, "全域急停（Kill Switch）已啟動，已於送出前攔截", self.sc.kill_error_data())
            resp = self._mutate_session(sess, sess.api.reserve_stock, contract, share, **res_kw)
            try:
                wire = {"response": to_wire(resp)}
                exchange = _field_of(contract, "exchange")
            except Exception as exc:
                err = exc if isinstance(exc, RpcError) else sdk_error(exc, mutation=True)
                err.data = dict(err.data or {}, outcome_unknown=True, retryable=False)
                raise err
            if exchange is not _ABSENT and exchange is not None:
                wire["exchange"] = to_wire(exchange)
            return wire
        finally:
            sess.end_mutation()

    def _stock_reserve_query(self, params, fn_name):
        sess = self._session(params)
        if p_account(params) != "stock":
            raise RpcError(INVALID_PARAMS, "%s exists for the TW stock account only" % fn_name)
        timeout_ms = p_int(params, "timeout_ms", required=False, minimum=1000, maximum=15000, default=12000)
        fn = getattr(sess.api, fn_name, None)
        if fn is None:
            raise RpcError(SDK_ERROR, "shioaji SDK missing %s" % fn_name)
        q_kw = {"account": self._account(sess)}
        if accepts_kwarg(fn, "timeout"):
            q_kw["timeout"] = timeout_ms
        resp = self._call(fn, **q_kw)
        wire = to_wire(resp)
        if not isinstance(wire, dict):
            raise RpcError(SDK_ERROR, "%s returned non-object" % fn_name)
        if wire.get("error") is not None:
            raise RpcError(SDK_ERROR, "%s returned error: %s" % (fn_name, wire.get("error")))
        inner = wire.get("response")
        stocks = inner.get("stocks") if isinstance(inner, dict) else wire.get("stocks")
        if not isinstance(stocks, list):
            raise RpcError(SDK_ERROR, "%s missing stocks list" % fn_name)
        return {"stocks": stocks}

    def stock_reserve_summary(self, params):
        return self._stock_reserve_query(params, "stock_reserve_summary")

    def stock_reserve_detail(self, params):
        return self._stock_reserve_query(params, "stock_reserve_detail")

    # ---- account.* ----
    def account_positions(self, params):
        sess = self._session(params)
        t_kw = {"timeout": 12000} if accepts_kwarg(sess.api.list_positions, "timeout") else {}
        kind = p_account(params)
        if kind != "us":
            t_kw["unit"] = sdk_unit(self._sdk(), p_str(params, "unit", required=False, choices=UNITS, default="Common"))
        rows = self._call(sess.api.list_positions, self._account(sess, kind), **t_kw)
        if rows is None or isinstance(rows, (dict, str, bytes, bytearray)):
            raise RpcError(SDK_ERROR, "list_positions returned invalid rows")
        return {"positions": [_account_wire(row, "H" if kind == "us" else "S") for row in self._call(list, rows)]}

    def account_balance(self, params):
        sess = self._session(params)
        sdk_to = p_int(params, "timeout_ms", required=False, minimum=2000, maximum=15000, default=12000)
        t_kw = {"timeout": sdk_to} if accepts_kwarg(sess.api.account_balance, "timeout") else {}
        if p_account(params) == "us":
            acc = self._account(sess, "us")
            try:
                bal = sess.api.account_balance(acc, currency="USD", **t_kw)
            except TypeError as exc:
                _raise_if_session_invalid(exc)
                bal = self._call(sess.api.account_balance, acc, **t_kw)
            except Exception as exc:
                raise sdk_error(exc, False)
            return {"balance": _account_wire(bal, "H")}
        return {"balance": _account_wire(self._call(sess.api.account_balance, self._account(sess), **t_kw), "S")}

    def account_settlements(self, params):
        """M3 P1-5: an SDK answer of None means "unknown", so the wire carries JSON null (the C++ side then marks
        settlement_verified = false) - never `[]`, which would read as "verified: nothing pending"."""
        sess = self._session(params)
        acc = self._account(sess, p_account(params))
        sdk_to = p_int(params, "timeout_ms", required=False, minimum=2000, maximum=20000, default=12000)
        t_kw = {"timeout": sdk_to} if accepts_kwarg(sess.api.settlements, "timeout") else {}
        rows = self._call(sess.api.settlements, acc, **t_kw)
        return {"settlements": None if rows is None else to_wire(self._call(list, rows))}


# ------------------------------------------------------------------------------------------------------ CLI
USAGE = ("usage: sidecar.py --tier live|sim (--unix-socket PATH | --tcp-host 127.0.0.1 --tcp-port PORT)\n"
         "                  [--token-timeout SECONDS] [--max-sessions N]\n"
         "The first stdin line must be the one-time token; stdin EOF terminates the sidecar.\n")


def parse_args(argv):
    opts = {"tier": None, "unix_socket": None, "tcp_host": None, "tcp_port": None, "token_timeout": 30.0,
            "max_sessions": 4}
    it = iter(argv)
    for arg in it:
        if arg in ("-h", "--help"):
            raise SystemExit(USAGE)
        key = {"--tier": "tier", "--unix-socket": "unix_socket", "--tcp-host": "tcp_host", "--tcp-port": "tcp_port",
               "--token-timeout": "token_timeout", "--max-sessions": "max_sessions"}.get(arg)
        if key is None:
            raise ValueError("unknown argument: %s" % arg)
        value = next(it, None)
        if value is None:
            raise ValueError("%s requires a value" % arg)
        opts[key] = value
    if opts["tier"] not in ("live", "sim"):
        raise ValueError("--tier must be 'live' or 'sim'")
    if bool(opts["unix_socket"]) == bool(opts["tcp_host"] or opts["tcp_port"]):
        raise ValueError("choose exactly one transport: --unix-socket PATH or --tcp-host/--tcp-port")
    if not opts["unix_socket"]:
        if opts["tcp_host"] not in ("127.0.0.1", "::1"):
            raise ValueError("--tcp-host must be a loopback address (127.0.0.1 or ::1)")
        port = opts["tcp_port"]
        if port is None or not port.isdigit() or int(port) > 65535:
            raise ValueError("--tcp-port must be 0..65535 (0 = random)")
        opts["tcp_port"] = int(port)
    try:
        opts["token_timeout"] = float(opts["token_timeout"])
        opts["max_sessions"] = int(opts["max_sessions"])
    except ValueError:
        raise ValueError("--token-timeout / --max-sessions must be numeric")
    if opts["max_sessions"] < 1:
        raise ValueError("--max-sessions must be >= 1")
    return opts


def main(argv=None, broker_factory=ShioajiBroker):
    try:
        options = parse_args(sys.argv[1:] if argv is None else argv)
    except ValueError as exc:
        sys.stderr.write("sidecar: %s\n%s" % (exc, USAGE))
        return 2
    sidecar = Sidecar(options, broker_factory)
    code = sidecar.serve()
    if code != 0 or not sidecar.shutting_down:
        sidecar.request_shutdown("serve_returned", code)
    while True:  # _do_shutdown terminates the process with os._exit()
        time.sleep(1)


if __name__ == "__main__":
    sys.exit(main())
