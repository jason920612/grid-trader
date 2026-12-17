#!/usr/bin/env python3
"""Scripted test double for broker_sidecar/sidecar.py - same NDJSON JSON-RPC 2.0 protocol, no broker.

It reuses sidecar.py's real transport, token handshake, framing, lanes, error mapping and lifecycle (stdin EOF,
sys.shutdown, client disconnect) and only replaces the Shioaji adapter with a deterministic in-process exchange,
so M0-M5 C++ integration tests exercise the production protocol code without touching SinoPac.

Extra controls (test-only, namespaced ``fake.*``; see protocol.md section 8):
  fake.configure  {order_mode, cancel_mode, partial_fills, tick_interval_ms, tick_count, reject_msg,
                   settlements_none, us_snapshot_ts_ns, ...}
  fake.inject     {fault: "disconnect" | "stall" (n) | "session_down" | "push_tick" (code, close[, session, stale])
                   | "sdk_event" | "big_reply" (bytes) | "oversize_line" (bytes) | ...}
  fake.state      {} -> orders, subscriptions, config, logins (fresh SDK logins per session id)
session.open honours force / expect_login_id exactly like sidecar.py (M3 P1-3) and returns login_id.

order_mode:  fill | partial | partial_stay | reject | inactive | no_fill | timeout | sdk_error | sdk_timeout |
             sdk_disconnect | sdk_outcome_unknown | sdk_maintenance | sdk_ca_expired | sdk_not_signed
cancel_mode: ok | sdk_timeout | sdk_disconnect | sdk_error | sdk_maintenance
SDK failures are raised as real exception classes through sidecar.call_sdk(mutation=True), i.e. the exact error
mapping production uses (outcome_unknown defaults to TRUE; only the "definitely not sent" classes
SystemMaintenance / CaExpiredError / AccountNotSignError report false).
Quote events carry the required top-level `simtrade` boolean and Taipei datetimes with an explicit "+08:00".
CLI: same as sidecar.py plus  --scenario <order_mode>  (initial order_mode)
"""
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # -I drops the script dir; sidecar.py lives here
import sidecar  # noqa: E402  (same directory: the real protocol implementation)
from sidecar import (  # noqa: E402
    NO_REPLY, RpcError, INVALID_PARAMS, SESSION_NOT_FOUND, SESSION_LIMIT, CONTRACT_NOT_FOUND, ORDER_NOT_FOUND,
    p_str, p_int, p_bool, p_codes, validate_order_params, validate_session_open, call_sdk, QUOTE_TYPES, UNITS,
    p_account, p_region, validate_us_order_params,
)

ORDER_MODES = ("fill", "partial", "partial_stay", "reject", "inactive", "no_fill", "timeout", "sdk_error",
               "sdk_timeout", "sdk_disconnect", "sdk_outcome_unknown", "sdk_maintenance", "sdk_ca_expired",
               "sdk_not_signed", "sdk_validation_error")
CANCEL_MODES = ("ok", "sdk_timeout", "sdk_disconnect", "sdk_error", "sdk_maintenance")
SCALE = 10000
TAIPEI_OFFSET_S = 8 * 3600


def taipei_iso(epoch_s=None):
    """Current Asia/Taipei wall time with its explicit offset, e.g. "2026-12-07T09:01:02+08:00"."""
    t = time.time() if epoch_s is None else epoch_s
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(t + TAIPEI_OFFSET_S)) + sidecar.SDK_NAIVE_TZ_SUFFIX


# Stand-ins for the Shioaji exception hierarchy (class names are what travels on the wire).
class ShioajiError(Exception):
    pass





class ShioajiTimeoutError(ShioajiError, TimeoutError):
    pass


class ShioajiConnectionError(ShioajiError, ConnectionError):
    pass


class OrderOutcomeUnknownError(ShioajiError):
    pass


class SystemMaintenance(ShioajiError):  # HTTP 503: definitely not sent
    pass


class CaError(ShioajiError):
    pass


class CaExpiredError(CaError):  # definitely not sent
    pass


class AccountNotSignError(ShioajiError):  # definitely not sent
    pass


class ValidationError(ValueError):  # pydantic_core's ValidationError: NOT an SDK class -> outcome unknown (P1-3)
    pass


# The stand-ins ARE Shioaji SDK classes: the sidecar's module-origin gate (M2 red-team P1-3) only trusts a
# "definitely not sent" class name when the class itself is defined under the shioaji package.
for _cls in (ShioajiError, ShioajiTimeoutError, ShioajiConnectionError, OrderOutcomeUnknownError, SystemMaintenance,
             CaError, CaExpiredError, AccountNotSignError):
    _cls.__module__ = "shioaji.error"
ValidationError.__module__ = "pydantic_core._pydantic_core"

SDK_FAULTS = {
    "sdk_validation_error": (ValidationError, "1 validation error for StockOrder (fake pydantic)"),
    "sdk_error": (ShioajiError, "Fake SDK failure"),
    "sdk_timeout": (ShioajiTimeoutError, "Fake SDK timeout"),
    "sdk_disconnect": (ShioajiConnectionError, "Fake SDK connection reset"),
    "sdk_outcome_unknown": (OrderOutcomeUnknownError, "Fake HTTP 409: order outcome unknown"),
    "sdk_maintenance": (SystemMaintenance, "Fake HTTP 503: system maintenance"),
    "sdk_ca_expired": (CaExpiredError, "Fake CA certificate expired"),
    "sdk_not_signed": (AccountNotSignError, "Fake account not signed"),
}


def raise_sdk_fault(mode):
    """Raise the configured fault exactly the way a failing SDK mutation would surface it."""
    cls, msg = SDK_FAULTS[mode]

    def failing_sdk_call():
        raise cls(msg)

    call_sdk(failing_sdk_call, mutation=True)

CONTRACTS = {
    # code: (name, exchange, reference_e4, limit_up_e4, limit_down_e4, unit)
    "2330": ("TSMC", "TSE", 22600000, 24850000, 20350000, 1000),
    "2317": ("Hon Hai", "TSE", 2105000, 2315000, 1895000, 1000),
    "0050": ("Yuanta Taiwan 50", "TSE", 1980000, 2175000, 1785000, 1000),
    "6488": ("GlobalWafers", "OTC", 3500000, 3850000, 3150000, 1000),
}


US_CONTRACTS = {
    # code: (name, exchange, reference_e4)
    "AAPL": ("Apple", "NASDAQ", 1905000),
    "MSFT": ("Microsoft", "NASDAQ", 1950000),
    "SMH": ("VanEck Semiconductor ETF", "NASDAQ", 4492200),
    "TSLA": ("Tesla", "NASDAQ", 4140000),
}
STOCK_ACCOUNT = {"account_type": "S", "person_id": "A123456789", "broker_id": "9A95", "account_id": "0000001",
                 "signed": True, "username": "fake"}
US_ACCOUNT = {"account_type": "H", "person_id": "A123456789", "broker_id": "9A95", "account_id": "H000001",
              "signed": True, "username": "fake"}
BALANCE_STATUSES = ("Fetched", "Unfetch", "Fetching")


def utc_iso(epoch_s=None):
    t = time.time() if epoch_s is None else epoch_s
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(t)) + sidecar.US_NAIVE_TZ_SUFFIX


def fmt_e4(v):
    sign = "-" if v < 0 else ""
    v = abs(v)
    whole, frac = divmod(v, SCALE)
    if frac == 0:
        return "%s%d" % (sign, whole)
    return ("%s%d.%04d" % (sign, whole, frac)).rstrip("0")


def parse_e4(text):
    whole, _, frac = text.partition(".")
    return int(whole) * SCALE + int((frac + "0000")[:4])


class FakeBroker:
    def __init__(self, sc):
        self.sc = sc
        self.lock = threading.Lock()
        self.sessions = {}  # sid -> {"simulation", "subs": {key: stop_event}, "orders": {order_id: trade}}
        self.seq = 0
        self.stall_remaining = 0
        self.config = {"order_mode": sc.options.get("scenario") or "fill", "cancel_mode": "ok",
                       "partial_fills": None, "tick_interval_ms": 20, "tick_count": 0,
                       "reject_msg": "Fake reject: price out of band", "reserve_mode": "ok",
                       "balance_status": "Fetched", "positions_share_bug": False, "disposition": {},
                       "foreign_trade": False, "settlements_none": False, "us_snapshot_ts_ns": 0,
                       "settlements_failures": [], "settlements_calls": 0, "balance_delay_ms": 0,
                       "order_sync_failures": [],
                       "us_account_absent": False, "fractional_us_trade": False, "order_sync_delay_ms": 0,
                       "order_place_delay_ms": 0}
        self.place_calls = 0  # every order.place that reached the fake (proves "never re-sent")
        self.login_seq = 0
        self.logins = {}  # sid -> number of fresh SDK logins (a reuse never counts)
        self.reserved_stocks = {}
        self.reserve_details = []

    # ---- plumbing --------------------------------------------------------------------------------------------
    def methods(self):
        table = {
            "session.open": ("query", self.session_open), "session.close": ("query", self.session_close),
            "session.usage": ("query", self.session_usage), "session.ca_expiry": ("query", self.session_ca_expiry),
            "contract.fetch": ("query", self.contract_fetch), "contract.get": ("query", self.contract_get),
            "contract.info": ("query", self.contract_info),
            "quote.subscribe": ("quote", self.quote_subscribe), "quote.unsubscribe": ("quote", self.quote_unsubscribe),
            "quote.snapshots": ("quote", self.quote_snapshots),
            "order.place": ("order", self.order_place), "order.cancel": ("order", self.order_cancel),
            "order.sync": ("order", self.order_sync), "stock.reserve": ("order", self.stock_reserve),
            "stock.reserve_summary": ("query", self.stock_reserve_summary),
            "stock.reserve_detail": ("query", self.stock_reserve_detail),
            "account.positions": ("query", self.account_positions),
            "account.balance": ("query", self.account_balance),
            "account.settlements": ("query", self.account_settlements),
            "fake.configure": ("control", self.fake_configure), "fake.inject": ("control", self.fake_inject),
            "fake.state": ("control", self.fake_state),
        }
        return dict((name, (lane, self._stallable(name, fn))) for name, (lane, fn) in table.items())

    def _stallable(self, name, fn):
        def wrapper(params):
            if not name.startswith("fake."):
                with self.lock:
                    if self.stall_remaining > 0:
                        self.stall_remaining -= 1
                        return NO_REPLY  # injected hang: the client must time out
            return fn(params)
        return wrapper

    def sdk_info(self):
        return {"name": "fake-shioaji", "loaded": True, "version": "fake-1.8.0"}

    def session_count(self):
        with self.lock:
            return len(self.sessions)

    def close_all(self):
        with self.lock:
            sids = list(self.sessions.keys())
        for sid in sids:
            self._close(sid)

    def _close(self, sid):
        with self.lock:
            sess = self.sessions.pop(sid, None)
        if sess is None:
            return False
        for stop in sess["subs"].values():
            stop.set()
        self.sc.emit("evt.session", {"session_id": sid, "kind": "closed", "login_id": sess["login_id"]})
        return True

    def _session(self, params):
        sid = p_str(params, "session_id", max_len=64)
        with self.lock:
            sess = self.sessions.get(sid)
        if sess is None:
            raise RpcError(SESSION_NOT_FOUND, "no open session '%s'" % sid)
        return sid, sess

    @staticmethod
    def _contract(code):
        c = CONTRACTS.get(code)
        if c is None:
            raise RpcError(CONTRACT_NOT_FOUND, "contract '%s' not found" % code)
        name, exch, ref, up, down, unit = c
        return {"code": code, "symbol": exch + code, "name": name, "exchange": exch, "category": "24",
                "unit": unit, "reference": fmt_e4(ref), "limit_up": fmt_e4(up), "limit_down": fmt_e4(down),
                "day_trade": "Yes", "update_date": time.strftime("%Y/%m/%d")}

    @staticmethod
    def _us_contract(code):
        c = US_CONTRACTS.get(code)
        if c is None:
            raise RpcError(CONTRACT_NOT_FOUND, "US contract '%s' not found (region=US)" % code)
        name, exch, ref = c
        return {"code": code, "symbol": code, "name": name, "exchange": exch, "currency": "USD",
                "reference": fmt_e4(ref), "security_type": "STK"}

    def _any_contract(self, code, region):
        return self._us_contract(code) if region == "US" else self._contract(code)

    def _later(self, delay_s, fn, *args):
        t = threading.Timer(delay_s, fn, args)
        t.daemon = True
        t.start()

    # ---- session.* ---------------------------------------------------------------------------------------------
    def session_open(self, params):
        _key, _secret, simulation, sid = validate_session_open(self.sc, params)
        force = p_bool(params, "force", False)
        expect = p_int(params, "expect_login_id", required=False, minimum=1, maximum=2 ** 62)
        old_subs = []
        with self.lock:
            existing = self.sessions.get(sid)
            relogin = existing is not None and force and (expect is None or expect == existing["login_id"])
            if existing is not None and not relogin:
                reused, login_id = True, existing["login_id"]
            else:
                if existing is None and len(self.sessions) >= self.sc.options["max_sessions"]:
                    raise RpcError(SESSION_LIMIT, "max %d sessions per sidecar" % self.sc.options["max_sessions"])
                self.login_seq += 1
                login_id = self.login_seq
                self.logins[sid] = self.logins.get(sid, 0) + 1
                orders = existing["orders"] if existing is not None else {}  # the exchange keeps the day's orders
                if existing is not None:
                    old_subs = list(existing["subs"].values())  # SDK subscriptions die with the old login
                self.sessions[sid] = {"simulation": simulation, "subs": {}, "orders": orders, "login_id": login_id}
                reused = False
        for stop in old_subs:
            stop.set()
        us_acct = None if self.config["us_account_absent"] else dict(US_ACCOUNT)
        if not reused:
            self.sc.emit("evt.session", {"session_id": sid, "kind": "relogin" if relogin else "opened",
                                         "simulation": simulation, "login_id": login_id,
                                         "stock_account": dict(STOCK_ACCOUNT), "us_account": us_acct})
        accts = [dict(STOCK_ACCOUNT)] + ([us_acct] if us_acct is not None else [])
        return {"session_id": sid, "reused": reused, "relogin": relogin, "login_id": login_id,
                "simulation": simulation, "accounts": accts,
                "stock_account": dict(STOCK_ACCOUNT), "us_account": us_acct}

    def session_close(self, params):
        sid, _ = self._session(params)
        self._close(sid)
        return {"ok": True, "session_id": sid}

    def session_usage(self, params):
        self._session(params)
        return {"connections": 1, "bytes": 123456, "limit_bytes": 524288000, "remaining_bytes": 524164544}

    def session_ca_expiry(self, params):
        self._session(params)
        return {"expires_at": "2027-12-31T23:59:59+08:00"}

    # ---- contract.* --------------------------------------------------------------------------------------------
    def contract_fetch(self, params):
        self._session(params)
        return {"ok": True, "status": "Fetched"}

    def contract_get(self, params):
        self._session(params)
        return {"contract": self._contract(p_str(params, "code", max_len=16))}

    def contract_info(self, params):
        self._session(params)
        info = self._contract(p_str(params, "code", max_len=16))
        info.update({"security_type": "STK", "region": "TW", "disposition_level": 0, "attention_flag": False,
                     "trading_suspended": False, "margin_loan_ratio": "0.6", "disposition_prepay_ratio": None})
        with self.lock:
            info.update(self.config["disposition"].get(info["code"], {}))
        return {"stock_info": info}

    # ---- quote.* -----------------------------------------------------------------------------------------------
    def _tick_payload(self, sid, code, i, close_e4=None, simtrade=False, intraday_odd=False, region="TW",
                      us_session="Regular", stale=False):
        if region == "US":
            name, exch, ref = US_CONTRACTS[code]
            close = close_e4 if close_e4 is not None else ref + ((i % 5) - 2) * 100
            const_off = self.sc.options.get("clock_offset_ms") or 0
            tick_iso = utc_iso(time.time() + const_off / 1000.0) if const_off else utc_iso()
            return {"session_id": sid, "region": "US", "code": code, "intraday_odd": False, "simtrade": False,
                    "recv_ns": time.time_ns(),
                    "tick": {"code": code, "datetime": tick_iso, "open": fmt_e4(ref), "close": fmt_e4(close),
                             "high": fmt_e4(ref + 20000), "low": fmt_e4(ref - 20000), "volume": 10 + i % 5,
                             "session": us_session, "stale": stale, "tradable_status": 1}}
        name, exch, ref, _up, _down, _unit = CONTRACTS[code]
        close = close_e4 if close_e4 is not None else ref + ((i % 9) - 4) * 5000  # +-2.0 around the reference
        if intraday_odd and close_e4 is None:
            close += 10000  # the odd-lot book trades 1.0 above: proves it never moves the common price
        return {"session_id": sid, "region": "TW", "code": code, "intraday_odd": intraday_odd, "simtrade": simtrade,
                "recv_ns": time.time_ns(),
                "tick": {"code": code, "exchange": exch, "datetime": taipei_iso(),
                         "open": fmt_e4(ref), "close": fmt_e4(close), "high": fmt_e4(ref + 20000),
                         "low": fmt_e4(ref - 20000), "avg_price": fmt_e4(ref), "volume": 1 + i % 5,
                         "total_volume": 1000 + i, "amount": fmt_e4(close * (1 + i % 5)), "tick_type": 1 + i % 2,
                         "chg_type": 3, "price_chg": fmt_e4(close - ref), "pct_chg": "0", "seq": i,
                         "simtrade": simtrade, "suspend": False}}

    def _bidask_payload(self, sid, code, i, intraday_odd=False, simtrade=False, region="TW"):
        if region == "US":
            ref = US_CONTRACTS[code][2]
            return {"session_id": sid, "region": "US", "code": code, "intraday_odd": False, "simtrade": False,
                    "recv_ns": time.time_ns(),
                    "bidask": {"code": code, "datetime": utc_iso(), "session": "regular", "stale": False,
                               "bid_price": [fmt_e4(ref - 100)], "bid_volume": [120 + i],
                               "ask_price": [fmt_e4(ref + 100)], "ask_volume": [150 + i], "seq": i}}
        ref = CONTRACTS[code][2] + (10000 if intraday_odd else 0)
        return {"session_id": sid, "region": "TW", "code": code, "intraday_odd": intraday_odd, "simtrade": simtrade,
                "recv_ns": time.time_ns(),
                "bidask": {"code": code, "datetime": taipei_iso(),
                           "bid_price": [fmt_e4(ref - k * 5000) for k in range(1, 6)],
                           "bid_volume": [10 + k for k in range(5)],
                           "ask_price": [fmt_e4(ref + k * 5000) for k in range(1, 6)],
                           "ask_volume": [20 + k for k in range(5)], "seq": i, "simtrade": False}}

    def _ticker(self, sid, code, quote_type, stop, intraday_odd=False, region="TW"):
        interval = max(self.config["tick_interval_ms"], 1) / 1000.0
        limit = self.config["tick_count"]
        i = 0
        while not stop.is_set() and (limit <= 0 or i < limit):
            if quote_type == "tick":
                self.sc.emit("evt.tick", self._tick_payload(sid, code, i, intraday_odd=intraday_odd, region=region),
                             droppable=True)
            else:
                self.sc.emit("evt.bidask", self._bidask_payload(sid, code, i, intraday_odd, region=region), droppable=True)
            i += 1
            stop.wait(interval)

    def quote_subscribe(self, params):
        sid, sess = self._session(params)
        code = p_str(params, "code", max_len=16)
        quote_type = p_str(params, "quote_type", required=False, choices=QUOTE_TYPES, default="tick")
        intraday_odd = p_bool(params, "intraday_odd", False)
        region = p_region(params)
        if region == "US" and intraday_odd:
            raise RpcError(INVALID_PARAMS, "US quotes do not support intraday_odd")
        self._any_contract(code, region)
        key = "%s|%s|%s|%d" % (region, code, quote_type, int(intraday_odd)) if region == "US" else \
            "%s|%s|%d" % (code, quote_type, int(intraday_odd))
        with self.lock:
            fresh = key not in sess["subs"]
            if fresh:
                sess["subs"][key] = threading.Event()
                stop = sess["subs"][key]
        if fresh:
            threading.Thread(target=self._ticker, args=(sid, code, quote_type, stop, intraday_odd, region),
                             daemon=True, name="fake-ticker-" + key).start()
        return {"ok": True, "code": code, "quote_type": quote_type, "intraday_odd": intraday_odd, "region": region}

    def quote_unsubscribe(self, params):
        sid, sess = self._session(params)
        code = p_str(params, "code", max_len=16)
        quote_type = p_str(params, "quote_type", required=False, choices=QUOTE_TYPES, default="tick")
        intraday_odd = p_bool(params, "intraday_odd", False)
        region = p_region(params)
        key = "%s|%s|%s|%d" % (region, code, quote_type, int(intraday_odd)) if region == "US" else \
            "%s|%s|%d" % (code, quote_type, int(intraday_odd))
        with self.lock:
            stop = sess["subs"].pop(key, None)
        if stop is not None:
            stop.set()
        return {"ok": True, "code": code, "quote_type": quote_type, "intraday_odd": intraday_odd,
                "was_subscribed": stop is not None}

    def quote_snapshots(self, params):
        self._session(params)
        out = []
        if p_region(params) == "US":
            skip, missing = p_bool(params, "skip_missing", False), []
            with self.lock:
                configured_ts = self.config["us_snapshot_ts_ns"]
                ts = configured_ts or time.time_ns()
            for code in p_codes(params):
                if skip and code not in US_CONTRACTS:
                    missing.append(code)
                    continue
                c = self._us_contract(code)
                row = {"code": code, "close": c["reference"], "open": c["reference"], "volume": 0,
                       "change_rate": "0", "reference": c["reference"], "ts": ts}
                # The live simulator emits Regular ticks and books at any wall-clock hour.
                # Leave an injected source timestamp unlabelled to exercise session inference.
                if not configured_ts:
                    row["session"] = "Regular"
                out.append(row)
            return dict({"missing": missing} if skip else {}, snapshots=out)
        for code in p_codes(params):
            c = self._contract(code)
            out.append({"code": code, "exchange": c["exchange"], "close": c["reference"], "open": c["reference"],
                        "high": c["limit_up"], "low": c["limit_down"], "volume": 0, "total_volume": 12345,
                        "change_price": "0", "change_rate": "0",
                        # the SDK encodes Taipei wall time as a naive epoch; the wire carries true UTC (P1-4)
                        "ts": sidecar.snapshot_ts_to_utc_ns(time.time_ns() + sidecar.TAIPEI_UTC_OFFSET_NS)})
        return {"snapshots": out}

    # ---- order.* -----------------------------------------------------------------------------------------------
    def _trade(self, sid, o, status, msg="", account=None):
        with self.lock:
            self.seq += 1
            seq = self.seq
        oid = "fake%08d" % seq
        return {"order_id": oid, "seqno": "%06d" % seq, "ordno": "F%04d" % seq, "status": status,
                "status_code": "00" if status not in ("Failed",) else "88", "msg": msg,
                "order_quantity": o["quantity"], "deal_quantity": 0, "cancel_quantity": 0,
                "trade": {"contract": {"code": o["code"], "exchange": (CONTRACTS.get(o["code"]) or
                                                                     US_CONTRACTS[o["code"]])[1]},
                          "order": {"id": oid, "seqno": "%06d" % seq, "ordno": "F%04d" % seq, "action": o["action"],
                                    "price": o["price"], "quantity": o["quantity"], "price_type": o["price_type"],
                                    "time_in_force": o["time_in_force"], "order_lot": o.get("order_lot"),
                                    "order_cond": o.get("order_cond"), "custom_field": o["custom_field"] or "",
                                    "account": dict(account or STOCK_ACCOUNT)},
                          "status": {"id": oid, "status": status, "msg": msg, "deal_quantity": 0, "cancel_quantity": 0,
                                     "deals": []}}}

    def _order_event(self, sid, trade, op_type, op_code="00", op_msg=""):
        order = trade["trade"]["order"]
        self.sc.emit("evt.order", {"session_id": sid, "state": "SORDER", "state_name": "StockOrder", "event": {
            "operation": {"op_type": op_type, "op_code": op_code, "op_msg": op_msg},
            "order": dict(order), "status": {"id": order["id"], "status": trade["status"],
                                              "exchange_ts": str(time.time()), "cancel_quantity":
                                                  trade["cancel_quantity"]},
            "contract": dict(trade["trade"]["contract"])}})

    def _deal(self, sid, trade, qty):
        with self.lock:
            if trade["status"] in ("Cancelled", "Failed", "Inactive", "Filled"):
                return
            trade["deal_quantity"] += qty
            trade["trade"]["status"]["deal_quantity"] = trade["deal_quantity"]
            trade["status"] = "Filled" if trade["deal_quantity"] >= trade["order_quantity"] else "PartFilled"
            deal_no = len(trade["trade"]["status"]["deals"]) + 1
            order = trade["trade"]["order"]
            trade["trade"]["status"]["deals"].append({"seq": "%s-%d" % (order["id"], deal_no), "price": order["price"],
                                                      "quantity": qty, "ts": str(time.time())})
            trade["trade"]["status"]["status"] = trade["status"]
        self.sc.emit("evt.trades", {"session_id": sid, "state": "SDEAL", "state_name": "StockDeal", "event": {
            "trade_id": "%s-%d" % (order["id"], deal_no), "seqno": order["seqno"], "ordno": order["ordno"],
            "exchange_seq": "%06d" % deal_no, "action": order["action"], "code": trade["trade"]["contract"]["code"],
            "order_cond": order["order_cond"], "order_lot": order["order_lot"], "price": order["price"],
            "quantity": qty, "ts": str(time.time()), "custom_field": order["custom_field"],
            "status_after": trade["status"]}})

    def _set_status(self, sid, trade, status, op_type, op_code="00", op_msg=""):
        with self.lock:
            if trade["status"] in ("Cancelled", "Failed", "Filled") and status not in ("Cancelled", "Failed", "Filled"):
                return  # a late "Submitted" ack never resurrects an order that is already final
            trade["status"] = status
            trade["trade"]["status"]["status"] = status
        self._order_event(sid, trade, op_type, op_code, op_msg)

    def order_place(self, params):
        sid, sess = self._session(params)
        kind = p_account(params)
        if kind == "us":
            o = validate_us_order_params(params)
            self._us_contract(o["code"])
        else:
            o = validate_order_params(params)
            self._contract(o["code"])
        acct = US_ACCOUNT if kind == "us" else STOCK_ACCOUNT
        if self.sc.is_kill_active(kind):
            raise RpcError(sidecar.KILL_SWITCH, "全域急停（Kill Switch）已啟動，已於送出前攔截",
                           self.sc.kill_error_data())
        with self.lock:
            self.place_calls += 1
            place_delay_ms = int(self.config.get("order_place_delay_ms", 0) or 0)
        if place_delay_ms > 0:
            time.sleep(place_delay_ms / 1000.0)
        mode = self.config["order_mode"]
        if mode == "timeout":
            return NO_REPLY
        if mode in SDK_FAULTS:
            raise_sdk_fault(mode)
        if mode == "reject":
            trade = self._trade(sid, o, "Failed", self.config["reject_msg"], acct)
            with self.lock:
                sess["orders"][trade["order_id"]] = trade
            self._later(0.01, self._order_event, sid, trade, "New", "88", self.config["reject_msg"])
            return trade
        if mode == "inactive":
            trade = self._trade(sid, o, "Inactive", "Order inactive (fake)", acct)
            with self.lock:
                sess["orders"][trade["order_id"]] = trade
            self._later(0.01, self._order_event, sid, trade, "New", "00", "inactive")
            return trade
        trade = self._trade(sid, o, "PendingSubmit", "", acct)
        with self.lock:
            sess["orders"][trade["order_id"]] = trade
            # A timer can fill the order before the RPC thread serializes its acknowledgement.
            response = sidecar.to_wire(trade)
        self._later(0.01, self._set_status, sid, trade, "Submitted", "New")
        if mode == "fill":
            self._later(0.03, self._deal, sid, trade, o["quantity"])
        elif mode in ("partial", "partial_stay"):
            fills = self.config["partial_fills"] or [max(1, o["quantity"] // 2), o["quantity"] - max(1, o["quantity"] // 2)]
            if mode == "partial_stay":
                fills = fills[:1]
            for k, qty in enumerate(fills):
                if qty > 0:
                    self._later(0.03 + 0.03 * k, self._deal, sid, trade, qty)
        return response

    def order_cancel(self, params):
        sid, sess = self._session(params)
        order_id = p_str(params, "order_id", max_len=64)
        with self.lock:
            trade = sess["orders"].get(order_id)
            cancel_mode = self.config["cancel_mode"]
        if trade is None:
            raise RpcError(ORDER_NOT_FOUND, "order '%s' not found" % order_id)
        if cancel_mode != "ok":
            raise_sdk_fault(cancel_mode)
        with self.lock:
            cancellable = trade["status"] in ("PendingSubmit", "PreSubmitted", "Submitted", "PartFilled")
            if cancellable:
                trade["cancel_quantity"] = trade["order_quantity"] - trade["deal_quantity"]
                trade["trade"]["status"]["cancel_quantity"] = trade["cancel_quantity"]
                trade["status"] = trade["trade"]["status"]["status"] = "Cancelled"
            response = sidecar.to_wire(trade)
        if cancellable:
            self._order_event(sid, response, "Cancel")
        return response

    def order_sync(self, params):
        _, sess = self._session(params)
        delay_ms = self.config.get("order_sync_delay_ms") or 0
        if delay_ms > 0:
            time.sleep(delay_ms / 1000.0)
        with self.lock:
            failures = self.config.get("order_sync_failures") or []
            mode = failures.pop(0) if failures else None
        if mode == "sdk_timeout":
            raise sidecar.sdk_error(
                ShioajiTimeoutError("Timeout Topic: api/v1/order/update_status, Corr: c405, Timeout: 15000ms"), False)
        if mode is not None:
            raise RpcError(sidecar.SDK_ERROR, mode, {"retryable": True, "outcome_unknown": False})
        with self.lock:
            trades = [sidecar.to_wire(t) for t in sess["orders"].values()]
            if self.config["fractional_us_trade"]:
                trades.append({"order_id": "frac-us-1", "seqno": "888881", "ordno": "F001", "status": "Filled",
                               "status_code": "00", "msg": "", "order_quantity": 3, "deal_quantity": "2.5",
                               "cancel_quantity": 0,
                               "trade": {"contract": {"code": "AAPL"},
                                         "order": {"id": "frac-us-1", "action": "Buy", "price": "110", "quantity": 3,
                                                   "account": {"account_id": US_ACCOUNT["account_id"], "broker_id": US_ACCOUNT["broker_id"], "account_type": "H"}},
                                         "status": {"id": "frac-us-1", "status": "Filled", "deal_quantity": "2.5",
                                                    "deals": [{"price": "100", "quantity": "0.5"},
                                                              {"price": "110", "quantity": "2.0"}]}}})
                trades.append({"order_id": "whole-us-1", "seqno": "888882", "ordno": "F002", "status": "Filled",
                               "status_code": "00", "msg": "", "order_quantity": 3, "deal_quantity": "3.0",
                               "cancel_quantity": 0,
                               "trade": {"contract": {"code": "MSFT"},
                                         "order": {"id": "whole-us-1", "action": "Buy", "price": "110", "quantity": 3,
                                                   "account": {"account_id": US_ACCOUNT["account_id"], "broker_id": US_ACCOUNT["broker_id"], "account_type": "H"}},
                                         "status": {"id": "whole-us-1", "status": "Filled", "deal_quantity": "3.0",
                                                    "deals": [{"price": "100", "quantity": "0.5"},
                                                              {"price": "110", "quantity": "2.5"}]}}})
            if self.config["foreign_trade"]:  # another account's trade in list_trades: the C++ filter must drop it
                trades.append({"order_id": "foreign1", "seqno": "999999", "ordno": "X999", "status": "Filled",
                               "status_code": "00", "msg": "", "order_quantity": 1, "deal_quantity": 1,
                               "cancel_quantity": 0,
                               "trade": {"contract": {"code": "AAPL"},
                                         "order": {"id": "foreign1", "action": "Buy", "price": "100", "quantity": 1,
                                                   "account": {"account_id": "H999999", "account_type": "H"}},
                                         "status": {"id": "foreign1", "status": "Filled", "deal_quantity": 1,
                                                    "deals": [{"price": "100", "quantity": 1}]}}})
        return {"trades": trades}

    def stock_reserve(self, params):
        self._session(params)
        code = p_str(params, "code", max_len=16)
        self._contract(code)
        share = p_int(params, "share", minimum=1, maximum=10000000)
        if self.sc.is_kill_active("stock"):
            raise RpcError(sidecar.KILL_SWITCH, "全域急停（Kill Switch）已啟動，已於送出前攔截",
                           self.sc.kill_error_data())
        with self.lock:
            if self.config["reserve_mode"] == "fail":  # ReserveOrderResp(status=False)
                self.reserve_details.append({"code": code, "share": share, "status": False,
                                             "info": "預收券數量不足 (fake)", "order_datetime": taipei_iso()})
                return {"response": {"response": {"status": False, "info": "預收券數量不足 (fake)"}, "error": None}}
            self.reserved_stocks[code] = self.reserved_stocks.get(code, 0) + share
            self.reserve_details.append({"code": code, "share": share, "status": True,
                                         "info": "fake reserve %d shares of %s" % (share, code),
                                         "order_datetime": taipei_iso()})
        return {"response": {"response": {"status": True, "contract": {"code": code}, "share": share,
                                          "info": "fake reserve %d shares of %s" % (share, code)},
                             "error": None}}

    def stock_reserve_summary(self, params):
        self._session(params)
        with self.lock:
            stocks = [{"contract": {"code": c}, "reserved_share": sh, "reserved_amount": 0}
                      for c, sh in self.reserved_stocks.items() if sh > 0]
        return {"stocks": stocks}

    def stock_reserve_detail(self, params):
        self._session(params)
        with self.lock:
            return {"stocks": list(self.reserve_details)}

    # ---- account.* ---------------------------------------------------------------------------------------------
    def account_positions(self, params):
        self._session(params)
        if p_account(params) == "us":
            return {"positions": [{"code": "AAPL", "quantity": "10.5", "price": "190.5", "last_price": "195.25",
                                   "currency": "USD", "direction": "Buy"}]}
        unit = p_str(params, "unit", required=False, choices=UNITS, default="Common")
        qty = 2 if unit == "Common" else 2000
        yd = qty
        if unit == "Share" and self.config["positions_share_bug"]:
            yd = 2  # SDK bug: Unit.Share quantity scaled but yd_quantity still in LOTS
        return {"positions": [{"id": 0, "code": "2330", "direction": "Buy", "quantity": qty, "price": "2210.5",
                               "last_price": "2260", "pnl": "99000", "yd_quantity": yd, "cond": "Cash"}]}

    def account_balance(self, params):
        self._session(params)
        p_int(params, "timeout_ms", required=False, minimum=100, maximum=60000, default=12000)
        with self.lock:
            dly = int(self.config.get("balance_delay_ms", 0))
        if dly > 0:
            time.sleep(dly / 1000.0)
        if p_account(params) == "us":
            return {"balance": {"currency": "USD", "status": "Fetched", "available_balance": "25000.5",
                                "balance": "26000", "errmsg": ""}}
        return {"balance": {"acc_balance": "1000000", "date": time.strftime("%Y-%m-%d"), "errmsg": "",
                            "status": self.config["balance_status"]}}

    def account_settlements(self, params):
        self._session(params)
        p_int(params, "timeout_ms", required=False, minimum=100, maximum=60000, default=12000)
        mode = None
        with self.lock:
            self.config["settlements_calls"] = int(self.config.get("settlements_calls", 0)) + 1
            q = self.config.get("settlements_failures")
            if isinstance(q, list) and q:
                mode = q.pop(0)
            elif self.config["settlements_none"]:  # SDK answered None: unknown -> JSON null (P1-5), never []
                return {"settlements": None}
        if mode == "none":
            return {"settlements": None}
        if mode == "timeout":
            raise sidecar.sdk_error(ShioajiTimeoutError("fake settlements timeout"), False)
        if mode == "connection":
            raise sidecar.sdk_error(ShioajiConnectionError("fake settlements connection reset"), False)
        if mode == "maintenance":
            raise sidecar.sdk_error(SystemMaintenance("Fake HTTP 503: system maintenance"), False)
        if mode == "sdk_timeout_no_flag":
            raise RpcError(sidecar.SDK_TIMEOUT, "fake sdk timeout without retryable flag", {"exc_type": "ShioajiTimeoutError"})
        if mode == "http_429":
            raise RpcError(sidecar.SDK_ERROR, "Too many requests", {"exc_type": "ShioajiError", "status_code": 429})
        if mode == "bad_row":
            return {"settlements": [{"trade_date": time.strftime("%Y-%m-%d"), "currency": "USD"}]}
        if mode == "no_currency":
            return {"settlements": [{"settlement_date": time.strftime("%Y-%m-%d"), "net_amount": "-120.5"}]}
        if p_account(params) == "us":
            return {"settlements": [{"date": time.strftime("%Y-%m-%d"), "net_amount": "-120.5", "currency": "USD"}]}
        return {"settlements": [{"date": time.strftime("%Y-%m-%d"), "amount": "0", "T": 0},
                                {"date": time.strftime("%Y-%m-%d"), "amount": "-452100", "T": 1},
                                {"date": time.strftime("%Y-%m-%d"), "amount": "0", "T": 2}]}

    # ---- fake.* ------------------------------------------------------------------------------------------------
    def fake_configure(self, params):
        mode = p_str(params, "order_mode", required=False, choices=ORDER_MODES)
        cancel_mode = p_str(params, "cancel_mode", required=False, choices=CANCEL_MODES)
        fills = params.get("partial_fills")
        if fills is not None and not (isinstance(fills, list) and fills and
                                      all(isinstance(q, int) and not isinstance(q, bool) and q > 0 for q in fills)):
            raise RpcError(INVALID_PARAMS, "partial_fills must be a list of positive integers")
        with self.lock:
            if mode is not None:
                self.config["order_mode"] = mode
            if cancel_mode is not None:
                self.config["cancel_mode"] = cancel_mode
            if fills is not None:
                self.config["partial_fills"] = fills
            for k, lo, hi in (("tick_interval_ms", 1, 60000), ("tick_count", 0, 10000000)):
                v = p_int(params, k, required=False, minimum=lo, maximum=hi)
                if v is not None:
                    self.config[k] = v
            msg = p_str(params, "reject_msg", required=False, max_len=200)
            if msg is not None:
                self.config["reject_msg"] = msg
            for key, choices in (("reserve_mode", ("ok", "fail")), ("balance_status", BALANCE_STATUSES)):
                v = p_str(params, key, required=False, choices=choices)
                if v is not None:
                    self.config[key] = v
            for key in ("positions_share_bug", "foreign_trade", "settlements_none",
                        "us_account_absent", "fractional_us_trade"):
                if key in params:
                    self.config[key] = p_bool(params, key, False)
            dly = p_int(params, "order_sync_delay_ms", required=False, minimum=0, maximum=10000)
            if dly is not None:
                self.config["order_sync_delay_ms"] = dly
            pdly = p_int(params, "order_place_delay_ms", required=False, minimum=0, maximum=10000)
            if pdly is not None:
                self.config["order_place_delay_ms"] = pdly
            ts = p_int(params, "us_snapshot_ts_ns", required=False, minimum=0, maximum=2 ** 62)
            if ts is not None:
                self.config["us_snapshot_ts_ns"] = ts
            disp = params.get("disposition")
            if disp is not None:
                if not isinstance(disp, dict) or not all(isinstance(v, dict) for v in disp.values()):
                    raise RpcError(INVALID_PARAMS, "disposition must map codes to StockInfo field objects")
                self.config["disposition"] = disp
            sf = params.get("settlements_failures")
            if sf is not None:
                if not isinstance(sf, list) or not all(isinstance(x, str) for x in sf):
                    raise RpcError(INVALID_PARAMS, "settlements_failures must be a list of strings")
                self.config["settlements_failures"] = list(sf)
            osf = params.get("order_sync_failures")
            if osf is not None:
                if not isinstance(osf, list) or not all(isinstance(x, str) for x in osf):
                    raise RpcError(INVALID_PARAMS, "order_sync_failures must be a list of strings")
                self.config["order_sync_failures"] = list(osf)
            if p_bool(params, "reset_settlements_calls", False):
                self.config["settlements_calls"] = 0
            bd = p_int(params, "balance_delay_ms", required=False, minimum=0, maximum=10000)
            if bd is not None:
                self.config["balance_delay_ms"] = bd
            return {"config": dict(self.config)}

    def fake_inject(self, params):
        fault = p_str(params, "fault", choices=("disconnect", "stall", "session_down", "push_tick", "sdk_event",
                                                 "push_bidask", "freeze", "exit", "spawn_child", "big_reply",
                                                 "oversize_line"))
        if fault == "big_reply":  # a reply above max_line_bytes: the sidecar must answer an error instead (P1-2)
            n = p_int(params, "bytes", minimum=1, maximum=64 << 20)
            return {"ok": True, "fault": fault, "pad": "x" * n}
        if fault == "oversize_line":  # a raw over-long line straight onto the wire (bypasses every guard)
            n = p_int(params, "bytes", minimum=1, maximum=64 << 20)
            self.sc.outq.put(b'{"jsonrpc":"2.0","id":987654321,"result":{"pad":"' + b"x" * n + b'"}}\n')
            return {"ok": True, "fault": fault}
        if fault == "freeze":  # hung process: the reader stops, even sys.ping is never answered again
            def frozen(_raw):
                time.sleep(3600)
            self.sc._handle_line = frozen
            return {"ok": True, "fault": fault}
        if fault == "exit":  # crash without logout
            self._later(0.05, os._exit, 9)
            return {"ok": True, "fault": fault}
        if fault == "spawn_child":  # a grandchild process: must die with the sidecar's tree
            # The grandchild also writes its OWN pid to pid_file (the caller polls it).  subprocess, not os.spawnv:
            # on Windows the CRT spawn locks every fd, incl. the stdin the watcher thread is blocked reading.
            pid_file = p_str(params, "pid_file", max_len=512)
            import subprocess  # test double only (allowed for fake_sidecar.py, never for sidecar.py)
            child = subprocess.Popen([sys.executable, "-I", "-c",
                                      "import os, time\nwith open(%r, 'w') as f:\n    f.write(str(os.getpid()))\n"
                                      "time.sleep(600)\n" % pid_file],
                                     stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            return {"ok": True, "fault": fault, "pid": child.pid}
        if fault == "disconnect":
            def drop():
                try:
                    self.sc.sock.shutdown(2)
                except OSError:
                    pass
                # Windows does not wake our own blocked recv() on shutdown(): terminate explicitly, exactly as
                # the sidecar does when it observes a lost client connection.
                self.sc.request_shutdown("fault_injected_disconnect", 0)
            self._later(0.05, drop)
            return {"ok": True, "fault": fault}
        if fault == "stall":
            n = p_int(params, "count", required=False, minimum=1, maximum=1000, default=1)
            with self.lock:
                self.stall_remaining = n
            return {"ok": True, "fault": fault, "count": n}
        sid, sess = self._session(params)
        # M4 P1-2: session events carry the login generation like sidecar.py; `login_id` overrides it (a late
        # event of an OLDER login), `login_id: 0` sends an unstamped event (a pre-M4 sidecar)
        login_id = p_int(params, "login_id", required=False, minimum=0, maximum=2 ** 62, default=sess["login_id"])
        stamp = {"login_id": login_id} if login_id else {}
        if fault == "session_down":
            self.sc.emit("evt.session", dict({"session_id": sid, "kind": "session_down"}, **stamp))
        elif fault == "sdk_event":
            ec = p_int(params, "event_code", required=False, minimum=-1000, maximum=1000, default=13)
            rc = p_int(params, "resp_code", required=False, minimum=-1000, maximum=1000, default=0)
            info = p_str(params, "info", required=False, max_len=200) or "Reconnecting"
            self.sc.emit("evt.session", dict({"session_id": sid, "kind": "sdk_event", "resp_code": rc, "event_code": ec,
                                              "info": info, "event": "Session reconnecting (fake)"}, **stamp))
        elif fault == "push_bidask":
            code = p_str(params, "code", max_len=16)
            self._contract(code)
            self.sc.emit("evt.bidask", self._bidask_payload(sid, code, -1, p_bool(params, "intraday_odd", False),
                                                            p_bool(params, "simtrade", False)))
        else:
            region = p_region(params)
            code = p_str(params, "code", max_len=16)
            self._any_contract(code, region)
            simtrade = p_bool(params, "simtrade", False)
            raw_tick = params.get("raw_tick")
            if isinstance(raw_tick, dict):
                self.sc.emit("evt.tick", {"session_id": sid, "region": region, "code": code,
                                          "intraday_odd": p_bool(params, "intraday_odd", False),
                                          "simtrade": simtrade, "tick": dict(raw_tick),
                                          "recv_ns": time.time_ns()}, droppable=True)
            else:
                close = sidecar.p_decimal(params, "close")
                self.sc.emit("evt.tick", self._tick_payload(sid, code, -1, parse_e4(close), simtrade=simtrade,
                                                            intraday_odd=p_bool(params, "intraday_odd", False),
                                                            region=region,
                                                            us_session=p_str(params, "session", required=False,
                                                                             max_len=32, default="Regular"),
                                                            stale=p_bool(params, "stale", False)))
        return {"ok": True, "fault": fault}

    def fake_state(self, params):
        with self.lock:
            return {"config": dict(self.config), "stall_remaining": self.stall_remaining,
                    "place_calls": self.place_calls, "logins": dict(self.logins),
                    "sessions": dict((sid, {"subscriptions": sorted(s["subs"].keys()),
                                            "orders": dict((k, v["status"]) for k, v in s["orders"].items())})
                                     for sid, s in self.sessions.items())}


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    scenario = None
    clock_offset_ms = 0
    if "--scenario" in argv:
        i = argv.index("--scenario")
        if i + 1 >= len(argv) or argv[i + 1] not in ORDER_MODES:
            sys.stderr.write("fake_sidecar: --scenario must be one of %s\n" % (ORDER_MODES,))
            return 2
        scenario = argv[i + 1]
        del argv[i:i + 2]
    if "--clock-offset-ms" in argv:
        i = argv.index("--clock-offset-ms")
        if i + 1 >= len(argv):
            sys.stderr.write("fake_sidecar: --clock-offset-ms requires integer\n")
            return 2
        clock_offset_ms = int(argv[i + 1])
        del argv[i:i + 2]

    def factory(sc):
        sc.options["scenario"] = scenario
        sc.options["clock_offset_ms"] = clock_offset_ms
        return FakeBroker(sc)

    return sidecar.main(argv, broker_factory=factory)


if __name__ == "__main__":
    sys.exit(main())
