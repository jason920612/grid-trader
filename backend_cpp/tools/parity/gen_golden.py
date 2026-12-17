#!/usr/bin/env python3
"""Generate deterministic Python-vs-C++ golden vectors for GridTrader route C milestone M1.

Every expected value comes from the REAL Python backend (backend/engine/*, backend/brokers/shioaji_common.py,
backend/secrets_store.py and the auth functions of backend/main.py, extracted from its AST so importing the
FastAPI app - and its database / data directory - never happens).  Nothing under backend/ is modified; nothing
under data/, APIKEY/, certs/ or .env is read.

Money functions are computed by Python with binary floats.  For each money vector an exact-Decimal shadow of the
same formula is computed too; when Python's float result differs from the exact result the vector is accepted
ONLY if the shadow proves the input sits exactly on a rounding boundary (a half-cent / half-unit tie, an integer
floor/ceil edge or an exact equality comparison).  Such vectors are listed in the known-difference table and the
C++ implementation must match the exact value; every other vector must match Python bit for bit.

Output: backend_cpp/tests/golden/*.json + KNOWN_DIFFERENCES.md + manifest.json.
Run:    python backend_cpp/tools/parity/gen_golden.py      (re-executes itself with backend/.venv if pydantic
                                                           is missing from the current interpreter)
"""
import ast
import base64
import datetime as dt
import decimal
import hashlib
import hmac
import json
import os
import random
import subprocess
import sys
import tempfile
import types

HERE = os.path.dirname(os.path.abspath(__file__))
BACKEND_CPP = os.path.dirname(os.path.dirname(HERE))
REPO = os.path.dirname(BACKEND_CPP)
OUT_DIR = os.path.join(BACKEND_CPP, "tests", "golden")


def _ensure_interpreter():
    try:
        import pydantic  # noqa: F401
        import tzdata  # noqa: F401
        return
    except ImportError:
        pass
    if os.environ.get("GT_GOLDEN_REEXEC"):
        raise SystemExit("gen_golden: pydantic/tzdata unavailable even in backend/.venv")
    for cand in (os.path.join(REPO, "backend", ".venv", "Scripts", "python.exe"),
                 os.path.join(REPO, "backend", ".venv", "bin", "python")):
        if os.path.isfile(cand):
            env = dict(os.environ, GT_GOLDEN_REEXEC="1")
            raise SystemExit(subprocess.call([cand, "-B", os.path.abspath(__file__)] + sys.argv[1:], env=env))
    raise SystemExit("gen_golden: needs pydantic + tzdata (backend/.venv not found)")


_ensure_interpreter()
sys.path.insert(0, REPO)
os.environ.setdefault("GRIDTRADER_DB_PATH", ":memory:")

from backend.engine import calculator as calc  # noqa: E402
from backend.engine import corporate_actions as ca  # noqa: E402
from backend.engine import market_hours as mh  # noqa: E402
from backend.engine import odd_lot_pricing as olp  # noqa: E402
from backend.engine import reject_classifier as rc  # noqa: E402
from backend.brokers import base as bbase  # noqa: E402
from backend.brokers import shioaji_common as sjc  # noqa: E402
from backend import secrets_store as ss  # noqa: E402

D = decimal.Decimal
UTC = dt.timezone.utc
EPOCH = dt.datetime(1970, 1, 1, tzinfo=UTC)
KNOWN = []  # (group, id, field summary, reason)


def plain(x):
    """Python number -> plain decimal string without exponent (floats via their shortest repr)."""
    if x is None:
        return None
    if isinstance(x, bool):
        raise TypeError("bool is not a number")
    d = D(repr(x)) if isinstance(x, float) else D(x)
    s = format(d, "f")
    if "." in s:
        s = s.rstrip("0").rstrip(".")
    return "0" if s in ("-0", "") else s


def utc_ms(t):
    return (t - EPOCH) // dt.timedelta(milliseconds=1)


def from_ms(ms):
    return EPOCH + dt.timedelta(milliseconds=ms)


def write(name, payload):
    os.makedirs(OUT_DIR, exist_ok=True)
    with open(os.path.join(OUT_DIR, name), "w", encoding="utf-8", newline="\n") as fh:
        json.dump(payload, fh, ensure_ascii=False, indent=None, separators=(",", ":"), sort_keys=True)
        fh.write("\n")


# ===================================================================================== exact rounding shadow
class Shadow:
    """Exact-Decimal rounding helpers that record whether any step sat exactly on a rounding boundary."""

    def __init__(self):
        self.boundary = []

    def rnd(self, x, places, tag):
        q = D(1).scaleb(-places)
        scaled = x.scaleb(places)
        if scaled - scaled.to_integral_value(rounding=decimal.ROUND_FLOOR) == D("0.5"):
            self.boundary.append("%s: exact tie %s at %d dp" % (tag, x, places))
        return x.quantize(q, rounding=decimal.ROUND_HALF_EVEN)

    def floor_eps(self, x, tag):
        y = x + D("1e-9")
        fl = y.to_integral_value(rounding=decimal.ROUND_FLOOR)
        if y - fl < D("1e-10") or fl + 1 - y < D("1e-10"):
            self.boundary.append("%s: floor(x + 1e-9) at an integer edge (%s)" % (tag, y))
        return fl

    def ceil(self, x, tag):
        c = x.to_integral_value(rounding=decimal.ROUND_CEILING)
        if c == x:
            self.boundary.append("%s: ceil of an exact integer %s" % (tag, x))
        return c


def num_eq(py_value, exact):
    return D(repr(py_value)) == exact if isinstance(py_value, float) else D(py_value) == exact


# ============================================================================================== tick / lot
def gen_tick(r):
    symbols = ["2330", "0050", "006208", "00878", "00679B", "00937B", "00631L", "2317", "6488", "00919", "0056",
               " 0050 ", "00a", "00123456", "0012345", "AAPL", "", "00B", "00679b", "1101"]
    etf = [{"symbol": s, "is_etf": calc.is_tw_etf(s), "is_bond_etf": calc.is_tw_bond_etf(s)} for s in symbols]
    ticks = []
    for p in ["0", "0.01", "9.99", "10", "10.05", "49.95", "50", "50.1", "99.9", "100", "499.5", "500", "999",
              "1000", "1005", "5000"]:
        for e in (False, True):
            ticks.append({"price": p, "is_etf": e, "tick": plain(calc.tw_tick_size(float(p), e))})
    rounds = []
    dirs = ["nearest", "down", "up"]
    for _ in range(3500):
        sym = r.choice(["2330", "0050", "00679B", "2317", "6488", "00878"])
        tier = r.choice([(0, 10), (10, 50), (50, 100), (100, 500), (500, 1000), (1000, 3000)])
        price = D(r.randrange(tier[0] * 10000, tier[1] * 10000 + 1)) / 10000
        if r.random() < 0.3:
            price = price.quantize(D("0.01"))
        if r.random() < 0.05:
            price = D(r.choice(["0", "0.005", "0.01", "9.995", "49.975", "99.95", "499.75", "999.5"]))
        direction = r.choice(dirs)
        kw = {}
        if r.random() < 0.4:
            ref = price * D(r.choice(["0.95", "1", "1.03"]))
            kw["limit_down"] = float((ref * D("0.9")).quantize(D("0.0001")))
            kw["limit_up"] = float((ref * D("1.1")).quantize(D("0.0001")))
            kw["clamp_action"] = r.choice([None, "BUY", "SELL"])
        if r.random() < 0.1:
            kw["is_etf"] = r.choice([True, False])
        out = calc.round_tw_price(float(price), sym, direction, **kw)
        v = {"price": plain(price), "symbol": sym, "direction": direction, "result": plain(out)}
        for k in ("limit_down", "limit_up"):
            if k in kw:
                v[k] = plain(kw[k])
        if kw.get("clamp_action"):
            v["clamp_action"] = kw["clamp_action"]
        if "is_etf" in kw:
            v["is_etf"] = kw["is_etf"]
        rounds.append(v)
    us = []
    for i in range(1500):
        p = D(r.randrange(0, 3_000_000)) / 10000 if i % 3 else D(r.randrange(0, 600_000)) / 1000
        if i % 7 == 0:
            p = D(r.randrange(0, 60000)) / 1000 + D("0.005")  # ties
        py = round(float(p), 2)
        exact = p.quantize(D("0.01"), rounding=decimal.ROUND_HALF_EVEN)
        v = {"price": plain(p), "result": plain(exact)}
        if not num_eq(py, exact):
            v.update(known_diff=True, python=plain(py))
            KNOWN.append(("tick.round_us_price", plain(p), "python %s vs exact %s" % (plain(py), plain(exact)),
                          "exact half-cent tie: Python rounds the binary float, C++ the exact decimal (ties to even)"))
        us.append(v)
    lots = []
    for q in list(range(0, 2101, 7)) + [999, 1000, 1001, 499000, 499001, 499999, 500000, 998999, 1000000, 1234567, -5]:
        lots.append({"qty": q, "split": [[a, b] for a, b in calc.split_tw_common_odd(q)],
                     "valid": calc.is_valid_tw_order_qty(q), "snap": calc.snap_tw_order_qty(q)})
    write("tick_lot.json", {"etf": etf, "tick": ticks, "round_tw": rounds, "round_us": us, "lots": lots})
    return len(etf) + len(ticks) + len(rounds) + len(us) + len(lots)


# ==================================================================================================== fees
def tw_leg_shadow(sh, action, qty, price, lot, symbol, disc, odd_min, common_min, stock_tax, etf_tax):
    gross = sh.rnd(qty * price, 2, "gross")
    min_fee = odd_min if lot == "IntradayOdd" else common_min
    raw = gross * D("0.001425") * disc
    floored = sh.floor_eps(raw, "commission")
    active = disc > 0 or min_fee > 0
    commission = sh.rnd(max(floored, min_fee), 2, "commission") if active else D(0)
    tax = D(0)
    if action == "SELL":
        if calc.is_tw_bond_etf(symbol):
            rate = D(0)
        elif calc.is_tw_etf(symbol):
            rate = etf_tax / 100
        else:
            rate = stock_tax / 100
        tax = sh.floor_eps(gross * rate, "tax")
    return {"quantity": qty, "order_lot": lot, "gross": gross, "raw_commission": sh.rnd(raw, 4, "raw_commission"),
            "hit_min_fee": bool(active and floored < min_fee), "commission": commission, "tax": tax,
            "total_fees": sh.rnd(commission + tax, 2, "leg_total")}


def gen_fees_tw(r):
    out = []
    symbols = ["2330", "0050", "00679B", "2317", "006208", "6488"]
    for i in range(2202):
        if i == 2200:
            r = random.Random(21)  # Keep all later groups' seeded inputs unchanged.
        action = r.choice(["BUY", "SELL"])
        symbol = r.choice(symbols)
        qty = r.choice([0, 1, 5, 37, 999, 1000, 1001, 2500, 12345, 499000, 499999, 1000000, r.randrange(1, 60000)])
        tier = r.choice([(1, 10, 100), (10, 50, 20), (50, 100, 10), (100, 500, 2), (500, 1000, 1), (1000, 2000, 1)])
        price = D(r.randrange(tier[0] * tier[2], tier[1] * tier[2])) / tier[2]
        if i % 50 == 0:
            price = D(0)
        disc = D(r.choice(["0.2", "0.28", "0.6", "1", "0", "0.35", "0.5", "1.2", "-0.1"]))
        odd_min = D(r.choice(["1", "0", "0.5", "1"]))
        common_min = D(r.choice(["20", "0", "20", "25"]))
        stock_tax = D(r.choice(["0.3", "0.15", "0.3"]))
        etf_tax = D(r.choice(["0.1", "0", "0.1"]))
        order_type = r.choice(["LMT", "LMT", "MKT"])
        tif = r.choice(["ROD", "DAY", "IOC", "FOK", "ROD"])
        actual = r.choice([None, None, None, "Common", "IntradayOdd"])
        if i >= 2200:
            action, symbol, actual, order_type, tif = "BUY", "2317", None, "LMT", "ROD"
            disc, odd_min, common_min = D("0.2"), D(1), D(20)
            qty, price = (1001, D(10)) if i == 2200 else (500, D(100))
        kw = dict(tw_fee_discount=float(disc), tw_odd_lot_min_fee_twd=float(odd_min),
                  tw_common_lot_min_fee_twd=float(common_min), tw_stock_tax_rate_pct=float(stock_tax),
                  tw_etf_tax_rate_pct=float(etf_tax), order_type=order_type, tif=tif, actual_order_lot=actual)
        fb = calc.compute_tw_order_fees(action, qty, float(price), symbol, **kw)
        vec = {"id": i, "action": action, "qty": qty, "price": plain(price), "symbol": symbol, "discount": plain(disc),
               "odd_min": plain(odd_min), "common_min": plain(common_min), "stock_tax": plain(stock_tax),
               "etf_tax": plain(etf_tax), "order_type": order_type, "tif": tif, "actual_lot": actual,
               "strategy": fb.tw_lot_strategy, "label": fb.tw_lot_summary_zh}
        py = {"unit_price": fb.unit_price, "gross": fb.gross_order_value_usd, "rate_pct": fb.applied_fee_rate_pct,
              "commission": fb.commission_usd, "tax": fb.tax_usd, "total_fees": fb.total_fees_usd,
              "net": fb.net_settlement_usd, "cash_delta": fb.cash_delta_usd}
        py_legs = [{"quantity": l["quantity"], "order_lot": l["order_lot"], "commission": l["commission_twd"],
                    "tax": l["tax_twd"], "total_fees": l["total_fees_twd"]} for l in fb.tw_legs]
        # exact shadow of the same computation
        sh = Shadow()
        dsc = max(min(disc, D(1)), D(0))
        prc = max(price, D(0))
        ex = {"unit_price": sh.rnd(prc, 2, "unit_price")}
        if qty <= 0 or prc <= 0:
            ex.update(gross=D(0), rate_pct=sh.rnd(D("0.1425") * dsc, 4, "rate"), commission=D(0), tax=D(0),
                      total_fees=D(0), net=D(0), cash_delta=D(0))
            legs = []
        else:
            if actual in ("Common", "IntradayOdd"):
                spec = [(qty, actual)]
            else:
                ot, tf = order_type, tif
                if (ot == "MKT" or tf in ("IOC", "FOK")) and (qty < 1000 or qty % 1000):
                    ot, tf = "LMT", "ROD"
                spec = ([(c, "Common") for c in calc._split_common_lots_max499(qty)]
                        if (ot == "MKT" or tf in ("IOC", "FOK")) else calc.split_tw_common_odd(qty))
            legs = [tw_leg_shadow(sh, action, q, prc, lot, symbol, dsc, max(odd_min, D(0)), max(common_min, D(0)),
                                  max(stock_tax, D(0)), max(etf_tax, D(0))) for q, lot in spec if q > 0]
            g = sh.rnd(sum((l["gross"] for l in legs), D(0)), 2, "gross_total")
            c = sh.rnd(sum((l["commission"] for l in legs), D(0)), 2, "comm_total")
            t = sh.rnd(sum((l["tax"] for l in legs), D(0)), 2, "tax_total")
            f = sh.rnd(c + t, 2, "fees_total")
            net = sh.rnd(g + f, 2, "net") if action == "BUY" else sh.rnd(g - f, 2, "net")
            ex.update(gross=g, commission=c, tax=t, total_fees=f, net=net, cash_delta=-net if action == "BUY" else net,
                      rate_pct=sh.rnd(c / g * 100, 4, "rate") if g > 0 else D(0))
        if action == "BUY":
            for leg in legs:
                gross = leg["gross"]
                statutory = max(20 if leg["quantity"] >= 1000 else 1, int(gross * D("0.001425")))
                leg["reserve_twd"] = gross + max(leg["commission"], statutory)
            ex["reserve_net"] = sum((leg["reserve_twd"] for leg in legs), D(0))
            py["reserve_net"] = fb.buy_cash_reserve_net
        same = all(num_eq(py[k], ex[k]) for k in ex) and len(py_legs) == len(legs) and all(
            num_eq(a[k], b[k]) for a, b in zip(py_legs, legs) for k in ("commission", "tax", "total_fees"))
        if not same and not sh.boundary:
            raise RuntimeError("TW fee shadow mismatch without a rounding boundary: %r py=%r ex=%r" % (vec, py, ex))
        vec["expected"] = {k: plain(v) for k, v in ex.items()}
        vec["legs"] = [{"quantity": l["quantity"], "order_lot": l["order_lot"], "gross": plain(l["gross"]),
                        "raw_commission": plain(l["raw_commission"]), "hit_min_fee": l["hit_min_fee"],
                        "commission": plain(l["commission"]), "tax": plain(l["tax"]),
                        "total_fees": plain(l["total_fees"]),
                        "reserve_twd": plain(l["reserve_twd"]) if action == "BUY" else None} for l in legs]
        vec["expected"].setdefault("reserve_net", None)
        if not same:
            vec["known_diff"] = True
            vec["python"] = {k: plain(v) for k, v in py.items()}
            KNOWN.append(("fees_tw", i, "py %r" % vec["python"], "; ".join(sh.boundary)))
        out.append(vec)
    errors = []
    for qty in (1, 999, 1500, 2001):
        for ot, tf in (("MKT", "ROD"), ("LMT", "IOC"), ("LMT", "FOK"), ("MKT", "DAY")):
            try:
                calc.optimize_tw_order_legs("BUY", qty, 100.0, "2330", order_type=ot, tif=tf)
                errors.append({"qty": qty, "order_type": ot, "tif": tf, "error": None})
            except ValueError as exc:
                errors.append({"qty": qty, "order_type": ot, "tif": tf, "error": str(exc)})
    write("fees_tw.json", {"vectors": out, "optimize_errors": errors})
    return len(out) + len(errors)


def gen_fees_us(r):
    out = []
    for i in range(2201):
        if i == 2200:
            r = random.Random(21)
        action = r.choice(["BUY", "SELL"])
        qty = r.choice([0, 1, 3, 10, 100, 250, 1000, 5000, 50000, 60241, r.randrange(1, 3000)])
        price = D(r.randrange(1, 60000000)) / 10000 if i % 4 else D(r.randrange(1, 100000)) / 100
        if i % 61 == 0:
            price = D(0)
        used = D(r.choice(["0", "0", "10000", "39999.99", "45000", "49990", "50000", "60000", str(r.randrange(0, 70000))]))
        cap = D(r.choice(["50000", "50000", "0", "100000", "30000"]))
        promo = D(r.choice(["0.08", "0.08", "0.1", "0.05"]))
        overflow = D(r.choice(["1", "1", "0.5"]))
        omin = D(r.choice(["0", "0", "5", "39.9"]))
        taf = D(r.choice(["0.000166", "0.000166", "0.000195"]))
        tafmax = D(r.choice(["8.3", "8.3", "9.79"]))
        sec = D(r.choice(["0", "0", "27.8", "8"]))
        if i % 97 == 0:  # exact equality boundary: notional == remaining promo quota
            qty, price, used, cap = 100, D("100.1"), D("39989.99"), D("50000")
        if i == 2200:
            action, qty, price, used, cap = "SELL", 1, D(2), D(50000), D(50000)
            promo, overflow, omin, taf, tafmax, sec = map(D, ("0.08", "1", "5", "0.000166", "8.3", "0"))
        fb = calc.compute_order_fees(action, qty, float(price), float(used), float(cap), float(promo), float(overflow),
                                     float(omin), float(taf), float(tafmax), float(sec))
        vec = {"id": i, "action": action, "qty": qty, "price": plain(price), "used_before": plain(used),
               "cap": plain(cap), "promo_pct": plain(promo), "overflow_pct": plain(overflow), "overflow_min": plain(omin),
               "taf_per_share": plain(taf), "taf_max": plain(tafmax), "sec_per_million": plain(sec)}
        py = {"unit_price": fb.unit_price, "gross": fb.gross_order_value_usd, "rate_pct": fb.applied_fee_rate_pct,
              "used_before_r": fb.monthly_used_before_usd, "used_after": fb.monthly_used_after_usd,
              "cap_r": fb.monthly_cap_usd, "commission": fb.commission_usd, "taf": fb.taf_fee_usd, "sec": fb.sec_fee_usd,
              "total_fees": fb.total_fees_usd, "net": fb.net_settlement_usd, "cash_delta": fb.cash_delta_usd}
        sh = Shadow()
        prc = max(price, D(0))
        gross = sh.rnd(qty * prc, 2, "gross")
        ub, cp = max(used, D(0)), max(cap, D(0))
        ua = sh.rnd(ub + gross, 2, "used_after")
        ex = {"unit_price": sh.rnd(prc, 2, "unit_price"), "used_before_r": sh.rnd(ub, 2, "ub"), "cap_r": sh.rnd(cp, 2, "cap")}
        warning = None
        overflow_flag = False
        if gross <= 0 or qty <= 0:
            ex.update(gross=D(0), rate_pct=promo, used_after=ex["used_before_r"], commission=D(0), taf=D(0), sec=D(0),
                      total_fees=D(0), net=D(0), cash_delta=D(0))
        else:
            remaining = max(cp - ub, D(0))
            if remaining == gross:
                sh.boundary.append("notional exactly equals the remaining promo quota (float residue)")
            pn = min(gross, remaining)
            on = max(gross - pn, D(0))
            overflow_flag = on > 0
            rawc = pn * promo / 100 + on * overflow / 100
            if overflow_flag and omin > 0:
                rawc = max(rawc, omin)
            comm = sh.rnd(max(rawc, D("0.01")), 2, "commission")
            taf_fee = sec_fee = D(0)
            if action == "SELL":
                taf_fee = sh.rnd(min(sh.ceil(qty * taf * 100, "taf") / 100, tafmax), 2, "taf")
                sec_fee = sh.rnd(gross * sec / 1000000, 2, "sec")
            tot = sh.rnd(comm + taf_fee + sec_fee, 2, "total")
            net = sh.rnd(gross + tot, 2, "net") if action == "BUY" else sh.rnd(gross - tot, 2, "net")
            ex.update(gross=gross, rate_pct=sh.rnd(comm / gross * 100, 4, "rate"), used_after=ua, commission=comm,
                      taf=taf_fee, sec=sec_fee, total_fees=tot, net=net, cash_delta=-net if action == "BUY" else net)
            pg = lambda x: "%g" % float(x)  # noqa: E731  (params are exact decimals: float 'g' is exact here)
            if overflow_flag:
                sh.rnd(on, 0, "overflow_dollars")
                warning = ("此筆將使本月累計交易額達 ${:,.0f}，超出 {}% 優惠費率月額度上限 ${:,.0f}！"
                           "超出額度 ${:,.0f} 已改以牌告上限 {}% 試算（實際依券商約定費率為準）。").format(
                    ua, pg(promo), cp, on, pg(overflow))
            elif cp > 0 and ua >= cp * D("0.8"):
                if ua == cp * D("0.8"):
                    sh.boundary.append("used_after exactly at the 80% warning threshold")
                pct = sh.rnd(ua / cp * 100, 1, "warn_pct")
                warning = "成交後本月交易額將達優惠上限 {}%（${:,.0f} / ${:,.0f}）。".format(pct, ua, cp)
        if action == "BUY":
            ex["reserve_net"] = ex["net"]
            py["reserve_net"] = fb.buy_cash_reserve_net
        same = (all(num_eq(py[k], ex[k]) for k in ex) and fb.is_overflow_rate == overflow_flag and fb.warning == warning)
        if not same and not sh.boundary:
            raise RuntimeError("US fee shadow mismatch without a boundary: %r\npy=%r w=%r\nex=%r w=%r"
                               % (vec, py, fb.warning, ex, warning))
        vec["expected"] = {k: plain(v) for k, v in ex.items()}
        vec["expected"].setdefault("reserve_net", None)
        vec["expected"]["is_overflow"] = overflow_flag
        vec["expected"]["warning"] = warning
        if not same:
            vec["known_diff"] = True
            vec["python"] = {k: plain(v) for k, v in py.items()}
            vec["python"]["is_overflow"] = fb.is_overflow_rate
            vec["python"]["warning"] = fb.warning
            KNOWN.append(("fees_us", i, "py %r" % {k: vec["python"][k] for k in ("gross", "commission", "net")},
                          "; ".join(sh.boundary)))
        out.append(vec)
    write("fees_us.json", {"vectors": out})
    return len(out)


# ============================================================================================ calendars
def date_range(a, b):
    d = a
    while d <= b:
        yield d
        d += dt.timedelta(days=1)


def gen_calendar():
    days = list(date_range(dt.date(2024, 1, 1), dt.date(2030, 12, 31)))
    pick = lambda fn: [d.isoformat() for d in days if fn(d)]  # noqa: E731
    out = {
        "range": ["2024-01-01", "2030-12-31"],
        "nyse_holidays": {str(y): sorted(d.isoformat() for d in mh.get_nyse_holidays(y)) for y in range(2020, 2036)},
        "us_settlement_holidays": {str(y): sorted(d.isoformat() for d in mh.get_us_settlement_holidays(y))
                                   for y in range(2020, 2036)},
        "good_friday": {str(y): mh._good_friday(y).isoformat() for y in range(1990, 2041)},
        "nyse_early_close": pick(mh.is_nyse_early_close),
        "nyse_trading": pick(mh.is_nyse_trading_day),
        "us_settlement": pick(mh.is_us_settlement_day),
        "twse_holidays": {str(y): sorted(d.isoformat() for d in mh.get_twse_holidays(y)) for y in range(2024, 2031)},
        "twse_source": {str(y): mh.twse_calendar_source(y) for y in range(2024, 2031)},
        "twse_trading": pick(mh.is_twse_trading_day),
        "twse_settlement": pick(mh.is_twse_settlement_day),
        "prev_nyse": {d.isoformat(): mh.prev_nyse_trading_day(d).isoformat() for d in days[::5]},
        "prev_twse": {d.isoformat(): mh.prev_twse_trading_day(d).isoformat() for d in days[::5]},
        "us_add": [[d.isoformat(), n, mh.us_add_settlement_days(d, n).isoformat()] for d in days[::9] for n in (0, 1, 2, 5)],
        "tw_add": [[d.isoformat(), n, mh.tw_add_settlement_days(d, n).isoformat()] for d in days[::9] for n in (0, 1, 2, 5)],
    }
    # TWSE holidaySchedule payloads (rwd + OpenAPI shapes) -> parse + dynamic calendar effect
    payloads = [
        {"data": [["中華民國開國紀念日", "2028-01-01", "六", "依規定放假1日"],
                  ["國曆新年開始交易日", "2028-01-03", "一", "開始交易"],
                  ["農曆春節前最後交易日", "2028-01-20", "四", "最後交易"],
                  ["市場無交易，僅辦理結算交割作業", "2028-01-21", "五", "市場無交易，僅辦理結算交割作業。"],
                  ["農曆除夕", "2028-01-25", "二", ""], ["春節", "1170126", "三", "放假"],
                  ["和平紀念日", "117/02/28", "一", ""], ["bad", "2028-02-30", "", ""], ["short"]]},
        [{"Name": "勞動節", "Date": "20280501", "Description": "放假"},
         {"名稱": "端午節", "日期": "1170528", "說明": ""},
         {"Name": "", "Date": None, "Description": "x"}, {"Name": "週末", "Date": "2028-06-03"},
         {"Name": "結算交割", "Date": "2028-06-05", "Description": "僅辦理結算交割"}, "not a dict"],
        {"data": "oops"}, [], {"data": [[1, 20281010, 3, "國慶"]]},
    ]
    parsed = []
    for p in payloads:
        hol, so = mh.parse_twse_holiday_schedule(p)
        parsed.append({"payload": p, "holidays": sorted(d.isoformat() for d in hol),
                       "settlement_only": sorted(d.isoformat() for d in so)})
    raw_dates = ["1150101", "20260101", "2026-01-01", "115/01/01", "115/1/1", " 1151210 ", "1151332", "99/12/31",
                 "20261301", "2026/02/29", "2028/02/29", "abc", "", "2026-1-1", "10000101", "26-01-01"]
    out["parse_twse_date"] = [[s, (lambda d: d.isoformat() if d else None)(mh._parse_twse_date(s))] for s in raw_dates]
    out["schedules"] = parsed
    # dynamic year + observed closure effects
    mh.set_dynamic_twse_calendar(2028, {dt.date(2028, 1, 3), dt.date(2028, 2, 28)}, {dt.date(2028, 1, 21)})
    mh.register_observed_twse_closure(dt.date(2026, 8, 5))
    try:
        dyn_days = list(date_range(dt.date(2026, 7, 25), dt.date(2026, 8, 15))) + \
            list(date_range(dt.date(2027, 12, 25), dt.date(2028, 3, 5)))
        out["dynamic"] = {
            "dynamic_year": 2028, "dynamic_holidays": ["2028-01-03", "2028-02-28"], "dynamic_settlement_only": ["2028-01-21"],
            "observed": ["2026-08-05"],
            "source_2028": mh.twse_calendar_source(2028), "source_2026": mh.twse_calendar_source(2026),
            "days": [[d.isoformat(), mh.is_twse_holiday(d), mh.is_twse_trading_day(d), mh.is_twse_scheduled_trading_day(d),
                      mh.is_twse_settlement_day(d)] for d in dyn_days],
            "tw_add": [[d.isoformat(), n, mh.tw_add_settlement_days(d, n).isoformat()] for d in dyn_days for n in (1, 2)],
        }
    finally:
        mh.clear_dynamic_twse_calendar()
        mh.unregister_observed_twse_closure(dt.date(2026, 8, 5))
    write("calendar.json", out)
    return (len(days) * 5 + len(out["prev_nyse"]) * 2 + len(out["us_add"]) * 2 + len(parsed) + len(raw_dates)
            + len(out["dynamic"]["days"]) + len(out["dynamic"]["tw_add"]))


# ============================================================================================= sessions
SESSION_FIELDS = ("label_zh", "is_rth", "is_open_buffer", "can_execute_rth_now", "is_preopen_digest_window", "is_dst",
                  "rth_hours_tw", "et_time_str", "tw_time_str", "next_rth_exec_tw", "next_rth_exec_iso",
                  "seconds_until_rth_exec", "open_buffer_minutes", "et_date_str", "effective_et_date_str",
                  "is_closing_auction", "is_preopen_auction")


def session_vec(market, ms, buf):
    t = from_ms(ms)
    s = mh.get_market_session(market, now_utc=t, open_buffer_minutes=buf)
    v = {"ms": ms, "buf": buf, "session": s.session}
    for f in SESSION_FIELDS:
        v[f] = getattr(s, f)
    v["quiet_key"] = mh.quote_quiet_period_key(market, now_utc=t) if buf == 2 else None
    v["target_date"] = mh.target_trading_date_for_session(s, market)
    v["effective_market_date"] = mh.effective_market_tw_date(t) if market == "TW" else mh.effective_market_et_date(t)
    return v


def instants(r, tz, days, local_times, n_random):
    out = set()
    for d in days:
        for hh, mi, sec in local_times:
            out.add(utc_ms(dt.datetime(d.year, d.month, d.day, hh, mi, sec, tzinfo=tz).astimezone(UTC)))
    lo = utc_ms(dt.datetime(2024, 1, 1, tzinfo=UTC))
    hi = utc_ms(dt.datetime(2031, 1, 1, tzinfo=UTC))
    for _ in range(n_random):
        out.add(r.randrange(lo, hi) // 1000 * 1000 + r.choice([0, 0, 0, 1, 999, 500]))
    return sorted(out)


def gen_sessions(r):
    us_days = set()
    for y in range(2024, 2031):
        w = [mh._nth_weekday(y, 3, 6, 2), mh._nth_weekday(y, 11, 6, 1)]  # DST switch Sundays
        for base in w:
            us_days.update(base + dt.timedelta(days=k) for k in range(-3, 3))
        us_days.update(mh.get_nyse_holidays(y))
        for h in list(mh.get_nyse_holidays(y)):
            us_days.update((h - dt.timedelta(days=1), h + dt.timedelta(days=1)))
        us_days.update(d for d in (dt.date(y, 7, 3), dt.date(y, 12, 24), mh._nth_weekday(y, 11, 3, 4) + dt.timedelta(days=1)))
        us_days.update((dt.date(y, 1, 1), dt.date(y, 12, 31), dt.date(y, 1, 2)))
    us_times = [(1, 30, 0), (3, 59, 59), (4, 0, 0), (9, 15, 0), (9, 29, 59), (9, 30, 0), (9, 31, 59), (9, 32, 0),
                (12, 59, 59), (13, 0, 0), (15, 59, 59), (16, 0, 0), (19, 59, 59), (20, 0, 0), (21, 0, 0)]
    et = mh.ET_TZ
    us = []
    for ms in instants(r, et, sorted(us_days), us_times, 900):
        for buf in (2, 0, 5) if ms % 11 == 0 else (2,):
            us.append(session_vec("US", ms, buf))
    tw_days = set()
    for y in (2024, 2025, 2026, 2027, 2028):
        for h in mh.get_twse_holidays(y):
            tw_days.update((h - dt.timedelta(days=1), h, h + dt.timedelta(days=1)))
    tw_days.update(dt.date(2026, 12, 1) + dt.timedelta(days=k) for k in range(14))
    tw_times = [(0, 0, 0), (6, 0, 0), (7, 59, 59), (8, 0, 0), (8, 29, 0), (8, 29, 59), (8, 30, 0), (8, 44, 59),
                (8, 45, 0), (8, 59, 59), (9, 0, 0), (9, 4, 59), (9, 5, 0), (9, 15, 0), (13, 24, 59), (13, 25, 0),
                (13, 29, 59), (13, 30, 0), (14, 34, 59), (14, 35, 0), (23, 59, 59)]
    tw = [session_vec("TW", ms, 2) for ms in instants(r, mh.TW_TZ, sorted(tw_days), tw_times, 700)]
    # observed typhoon closure on Wed 2026-08-05
    mh.register_observed_twse_closure(dt.date(2026, 8, 5))
    try:
        typhoon = [session_vec("TW", utc_ms(dt.datetime(2026, 8, d, hh, mi, tzinfo=mh.TW_TZ).astimezone(UTC)), 2)
                   for d in (4, 5, 6) for hh, mi in ((8, 30), (9, 0), (13, 30), (15, 0))]
    finally:
        mh.unregister_observed_twse_closure(dt.date(2026, 8, 5))
    open_state = []
    for hh, mi in ((8, 59), (9, 0), (9, 4), (9, 5), (9, 14), (9, 15), (10, 0)):
        for fresh in (True, False):
            for tick in (True, False):
                for snap in (None, True, False):
                    st = mh.decide_tw_market_open_state(dt.datetime(2026, 12, 7, hh, mi, tzinfo=mh.TW_TZ),
                                                        contract_fresh_today=fresh, real_tick_after_open=tick,
                                                        snapshot_today_activity=snap)
                    open_state.append({"hh": hh, "mm": mi, "fresh": fresh, "tick": tick, "snap": snap, "state": st})
    misc = []
    for ms in instants(r, mh.TW_TZ, [dt.date(2026, 12, 7), dt.date(2026, 12, 5)], [(5, 59, 59), (6, 0, 0), (7, 59, 59),
                                                                                    (8, 0, 0), (13, 25, 0), (13, 29, 59)], 200):
        t = from_ms(ms)
        misc.append({"ms": ms, "maintenance": mh.is_sinopac_maintenance_window(t),
                     "closing_auction": mh.is_tw_closing_auction(t)})
    iso_dates = []
    for s in ["2026-03-08T06:59:59+00:00", "2026-03-08T07:00:00Z", "2026-12-07", "2026-12-07T09:29:59-05:00",
              "2026-12-07T14:30:00", "2026-12-07 14:30:00.123456+00:00", "2026-12-07T09:30:00+0800", "garbage", "",
              "2026-11-27T03:59:59-05:00", "2026-11-27T04:00:00-05:00", "2026-01-01T12:00:00+08", " 2026-12-08 "]:
        iso_dates.append({"iso": s, "et": mh.effective_market_et_date_from_iso(s), "tw": mh.effective_market_tw_date_from_iso(s),
                          "quote": mh.quote_trade_et_date_from_iso(s)})
    write("sessions.json", {"us": us, "tw": tw, "tw_typhoon": typhoon, "typhoon_date": "2026-08-05",
                            "open_state": open_state, "misc": misc, "iso_dates": iso_dates})
    return len(us) + len(tw) + len(typhoon) + len(open_state) + len(misc) + len(iso_dates)


def gen_settlement(r):
    out = []
    lo = utc_ms(dt.datetime(2024, 1, 1, tzinfo=UTC))
    hi = utc_ms(dt.datetime(2030, 12, 20, tzinfo=UTC))
    for i in range(1600):
        ms = r.randrange(lo, hi) // 1000 * 1000
        t = from_ms(ms)
        style = i % 4
        iso = (t.isoformat() if style == 0 else t.astimezone(mh.TW_TZ).isoformat() if style == 1
               else t.replace(tzinfo=None).isoformat() if style == 2 else t.astimezone(mh.ET_TZ).isoformat())
        now = from_ms(ms + r.choice([0, 1, 2, 3, 4, 6, 10]) * 86400000 + r.randrange(0, 86400000))
        ebd, ecd = r.choice([(0, 0), (0, 0), (1, 10), (2, 0)])
        v = {"iso": iso, "now_ms": utc_ms(now), "extra_bd": ebd, "extra_cd": ecd}
        for mk, sfn, ufn in (("us", mh.us_equity_fill_settlement_date, mh.is_us_equity_fill_unsettled),
                             ("tw", mh.tw_equity_fill_settlement_date, mh.is_tw_equity_fill_unsettled)):
            sd = sfn(iso, extra_business_days=ebd, extra_calendar_days=ecd)
            v[mk + "_settle"] = sd.isoformat() if sd else None
            v[mk + "_buy_unsettled"] = ufn(iso, "BUY", now_utc=now, buy_extra_business_days=ebd, buy_extra_calendar_days=ecd)
            v[mk + "_sell_unsettled"] = ufn(iso, "SELL", now_utc=now)
        out.append(v)
    for iso in ("", "not-a-date", "2026-10-09T15:00:00-04:00", "2026-10-12T15:00:00-04:00", "2026-02-11T10:00:00+08:00"):
        now = dt.datetime(2026, 10, 13, 12, tzinfo=UTC)
        v = {"iso": iso, "now_ms": utc_ms(now), "extra_bd": 0, "extra_cd": 0}
        for mk, sfn, ufn in (("us", mh.us_equity_fill_settlement_date, mh.is_us_equity_fill_unsettled),
                             ("tw", mh.tw_equity_fill_settlement_date, mh.is_tw_equity_fill_unsettled)):
            sd = sfn(iso)
            v[mk + "_settle"] = sd.isoformat() if sd else None
            v[mk + "_buy_unsettled"] = ufn(iso, "BUY", now_utc=now)
            v[mk + "_sell_unsettled"] = ufn(iso, "SELL", now_utc=now)
        out.append(v)
    write("settlement.json", {"vectors": out})
    return len(out)


# ============================================================================================== odd lot
def gen_odd_lot(r):
    out = []
    for i in range(1800):
        action = r.choice(["BUY", "SELL"])
        sym = r.choice(["2330", "0050", "2317", "6488", "00679B"])
        tier = r.choice([(5, 10, 100), (10, 50, 20), (50, 100, 10), (100, 500, 2), (500, 1000, 1), (1000, 1500, 1)])
        common = D(r.randrange(tier[0] * tier[2], tier[1] * tier[2])) / tier[2]
        intended = common + D(r.choice([-3, -1, 0, 0, 1, 2])) / tier[2]
        if i % 41 == 0:
            intended = D(0)
        if i % 43 == 0:
            common = D(0)

        def maybe_px(spread):
            if r.random() < 0.15:
                return None
            if r.random() < 0.05:
                return D(0)
            return (common * (1 + D(r.randrange(-spread, spread + 1)) / 1000)).quantize(D("0.01"))

        odd = None
        if r.random() > 0.08:
            odd = {"ask1": maybe_px(40), "bid1": maybe_px(40), "last": maybe_px(40),
                   "book_age_ms": r.choice([None, 0, 5000, 179999, 180000, 180001, 900000]),
                   "trade_age_ms": r.choice([None, 0, 60000, 180000, 180001])}
        ld = (common * D("0.9")).quantize(D("0.01")) if r.random() < 0.7 else None
        lu = (common * D("1.1")).quantize(D("0.01")) if r.random() < 0.7 else None
        q = None
        if odd is not None:
            f = lambda v: None if v is None else float(v)  # noqa: E731
            q = bbase.OddLotQuote(symbol=sym, ask1=f(odd["ask1"]), bid1=f(odd["bid1"]), last=f(odd["last"]),
                                  book_age_sec=None if odd["book_age_ms"] is None else odd["book_age_ms"] / 1000,
                                  trade_age_sec=None if odd["trade_age_ms"] is None else odd["trade_age_ms"] / 1000)
        raw = olp.odd_lot_limit_price(action, float(intended), float(common), q)
        # p0_guards._tw_odd_lot_adjusted_limit (engine method; its 4 lines reproduced verbatim around the real calls)
        if abs(raw - float(intended)) < 1e-9:
            final = float(intended)
        else:
            final = calc.round_tw_price(raw, sym, "up" if action == "BUY" else "down",
                                        limit_down=None if ld is None else float(ld),
                                        limit_up=None if lu is None else float(lu), clamp_action=action)
        enc = None if odd is None else {k: (plain(v) if isinstance(v, D) else v) for k, v in odd.items()}
        out.append({"action": action, "symbol": sym, "intended": plain(intended), "common": plain(common), "odd": enc,
                    "limit_down": plain(ld), "limit_up": plain(lu), "raw": plain(raw), "final": plain(final)})
    write("odd_lot.json", {"vectors": out})
    return len(out)


# ======================================================================================= rejects / status
def gen_reject_status():
    messages = [
        "", "   ", "憑證過期，請重新申請", "CA Expired", "Certificate expired at 2026", "系統維護中", "HTTP 503 Service",
        "Too Many Requests", "request throttled", "HTTP 429", "rate limit exceeded", "處置股票需預收款券", "全額交割股",
        "庫存不足", "可賣股數不足", "Insufficient Shares", "no position", "餘額不足", "Insufficient Buying Power",
        "exceed credit limit", "超出價格範圍", "漲停價格", "Limit Up reached", "price band violation", "非交易時間",
        "市場關閉", "Market is closed", "outside trading hours", "unknown error 4290", "委託失敗", "MAINTENANCE window",
        "處置 and 庫存不足", "漲跌停 + 非交易時間", "Out Of Price Range", "  market closed  ", "ＭＡＲＫＥＴ　ＣＬＯＳＥＤ"]
    codes = ["", "system_maintenance", " CA_EXPIRED ", "rate_limited", "closing_auction_restricted", "market_closed",
             "outcome_unknown", "other"]
    cls = [{"message": m, "code": c, "category": rc.classify_rejection(m, c)} for m in messages for c in codes[:3]] + \
          [{"message": "random text", "code": c, "category": rc.classify_rejection("random text", c)} for c in codes]
    cats = ["market_closed", "out_of_price_band", "insufficient_sellable_qty", "cash_or_quota_limit",
            "disposition_prepay_required", "ca_expired", "rate_limited", "system_maintenance", "other"]
    table = [{"category": c, "counting": rc.is_counting_rejection(c),
              "buy_delay": rc.non_counting_retry_delay_sec(c, "BUY"), "sell_delay": rc.non_counting_retry_delay_sec(c, "SELL"),
              "label_tw": rc.reject_label_zh(c, "TW"), "label_us": rc.reject_label_zh(c, "US")} for c in cats]
    statuses = []
    for raw in ["Filled", "PartFilled", "Status.PartFilled", "Inactive", "OrderStatus.Inactive", "Cancelled", "Expired",
                "Failed", "Rejected", "Submitted", "PreSubmitted", "PendingSubmit", "", "  filled ", "weird"]:
        for filled, ordered in ((0, 0), (0, 3), (1, 3), (3, 3), (4, 3)):
            statuses.append({"raw": raw, "filled": filled, "ordered": ordered,
                             "mapped": sjc.map_shioaji_status(raw, filled, ordered),
                             "inactive": sjc.is_inactive_status(raw)})
    balances = []
    for st in [None, "", "Fetched", "FetchStatus.Fetched", "Unfetch", "FetchStatus.Fetching", " fetched ", "Error"]:
        ok, raw = sjc.balance_fetch_ok(types.SimpleNamespace(status=st))
        balances.append({"status": st, "ok": ok, "raw": raw})
    excs = []

    def make(names, status_code=None, http_status=None, message="boom"):
        base = Exception
        for n in reversed(names[1:]):
            base = type(n, (base,), {})
        leaf = type(names[0], (base,), {})
        e = leaf(message)
        if status_code is not None:
            e.status_code = status_code
        if http_status is not None:
            e.http_status = http_status
        return e

    for names, sc_, hs in [(["OrderOutcomeUnknownError"], None, None), (["SystemMaintenance"], None, None),
                           (["CaExpiredError"], None, None), (["RateLimitError"], None, None),
                           (["Custom", "TooManyRequestsError"], None, None), (["MarketDataQueryUsageLimitError"], None, None),
                           (["HTTPError"], 429, None), (["HTTPError"], None, 429), (["HTTPError"], 503, None),
                           (["AuthError"], None, None), (["TokenError"], None, None), (["ShioajiValueError"], None, None),
                           (["AccountNotSignError"], None, None), (["ValidationError"], None, None),
                           (["TimeoutError"], None, None), (["Weird"], None, None),
                           (["SubOutcome", "OrderOutcomeUnknownError", "SystemMaintenance"], None, None)]:
        e = make(names, sc_, hs, "timed out after 4290 ms (HTTP 429?)")
        mro = [c.__name__ for c in type(e).__mro__ if c is not object]
        excs.append({"mro": mro, "status_code": sc_, "http_status": hs, "kind": sjc.classify_place_order_exception(None, e)})
    e_bool = make(["HTTPError"])
    e_bool.status_code = True  # bool is not an int status code
    excs.append({"mro": [c.__name__ for c in type(e_bool).__mro__ if c is not object], "status_code": None,
                 "http_status": None, "kind": sjc.classify_place_order_exception(None, e_bool), "note": "bool status_code"})
    write("reject_status.json", {"classify": cls, "table": table, "statuses": statuses, "balances": balances,
                                 "exceptions": excs})
    return len(cls) + len(table) + len(statuses) + len(balances) + len(excs)


# ==================================================================================== corporate actions
def gen_corporate():
    twse = [{"Date": "1151210", "Code": "2330", "Name": "台積電", "Exdividend": "息", "CashDividend": "5.0"},
            {"Date": "1151211", "Code": "2317", "Exdividend": "權息", "CashDividend": "3", "StockDividendRatio": "0.1"},
            {"Date": "1151212", "Code": "1101", "Exdividend": "權"},
            {"Date": "1151213", "Code": "2002", "CashDividend": "1.5"},
            {"Date": "1151214", "Code": "2603", "StockDividendRatio": "0.05", "CashDividend": "0"},
            {"Date": "", "Code": "9999", "Exdividend": "息"},
            {"Date": "1151215", "Code": "", "Exdividend": "息"},
            {"Date": "1151216", "Code": "2412", "Exdividend": "XD"},
            {"Date": "1151217", "Code": "2882", "Exdividend": "DR"},
            {"Date": "1151218", "Code": "2886", "Type": "Ex-Right"}, "junk", 5]
    tpex = [{"ExRrightsExDividendDate": "1151126", "SecuritiesCompanyCode": "00679B", "ExRrightsExDividend": "息",
             "CashDividend": "0.375"},
            {"ExRrightsExDividendDate": "1151127", "SecuritiesCompanyCode": "6488", "CashDividend": "4.5",
             "StockDividendRatio": "0"},
            {"ExRrightsExDividendDate": "1151128", "SecuritiesCompanyCode": "3105", "StockDividendRatio": "1,000.5"},
            {"除權息日期": "115/12/01", "公司代號": "5347", "除權息": "權息"},
            {"exDate": "2026-12-02", "stock_code_x": "8069", "現金股利": "2"},
            {"ExDate": "20261203", "OtherCode": "abc", "CashDividend": "1"},
            {"Date": "1151204", "Code": "2330", "Exdividend": "權"}]
    rwd = {"fields": ["Date", "Code", "Name", "Exdividend"],
           "data": [["1151205", "2454", "聯發科", "息"], ["1151206", "3008", "大立光", "權息"], ["1151207", "2603"], {"Date": "1151208", "Code": "2609", "Exdividend": "權"}]}
    aa = {"aaData": [["1151209", "1216", "息"]], "fields": ["Date", "Code", "Kind"]}
    weird = [{"Date": 1151210, "Code": 2330, "Exdividend": "息"}, {"Date": "1151210", "Code": "2330", "CashDividend": True},
             {"Date": "1151210", "Code": "2331", "CashDividend": None, "StockDividendRatio": "abc"},
             {"Date": "1151210", "Code": "2332", "CashDividend": "nan", "StockDividendRatio": "inf"},
             {"Date": "1151210", "Code": "2333", "CashDividend": " 1_000 "}, {"Date": "1151210", "Code": "2334", "CashDividend": "-5"},
             {"Date": "1151210", "Code": "2335", "CashDividend": 0.0, "StockDividendRatio": 0.25}]
    payloads = [twse, tpex, rwd, aa, weird, {}, [], {"data": None}]
    parsed = [{"payload": p, "schedule": ca.parse_ex_rights_schedule(p)} for p in payloads]
    merged = ca.merge_ex_rights_schedules(parsed[0]["schedule"], parsed[1]["schedule"], None)
    classify = []
    for sym in ("2330", "2317", "1101", "00679B", "00679b", "6488", "9999", "2454", "3008", ""):
        for date in ("2026-12-10", "2026-11-26", "2026-11-27", "2026-12-05", "2026-12-06", "2026-12-04"):
            classify.append({"symbol": sym, "date": date, "kind": ca.classify_corporate_action(sym, date, merged)})
    classify.append({"symbol": "2330", "date": "2026-12-10", "kind": ca.classify_corporate_action("2330", "2026-12-10", None),
                     "no_schedule": True})
    write("corporate_actions.json", {"parsed": parsed, "merged": merged,
                                     "merge_all_none": ca.merge_ex_rights_schedules(None, None), "classify": classify})
    return len(parsed) + len(classify) + 2


# ================================================================================================ crypto
class DeterministicSecrets:
    """Stand-in for the `secrets` module inside the extracted / imported backend code (reproducible vectors)."""

    def __init__(self, seed):
        self.counter = 0
        self.seed = seed

    def token_bytes(self, n):
        out = b""
        while len(out) < n:
            self.counter += 1
            out += hashlib.sha256(("%s/%d" % (self.seed, self.counter)).encode()).digest()
        return out[:n]

    def token_hex(self, n):
        return self.token_bytes(n).hex()

    def token_urlsafe(self, n):
        return base64.urlsafe_b64encode(self.token_bytes(n)).rstrip(b"=").decode("ascii")


def load_main_auth(fake_secrets, fake_time, signing_key):
    """Compile ONLY the auth functions of backend/main.py from its AST (the FastAPI app is never imported)."""
    import __future__
    path = os.path.join(REPO, "backend", "main.py")
    with open(path, "r", encoding="utf-8") as fh:
        tree = ast.parse(fh.read(), filename=path)
    wanted = {"_hash_pin", "_verify_pin_value", "_pin_session_binding", "_issue_device_session", "_verify_device_session"}
    nodes = [n for n in tree.body if isinstance(n, ast.FunctionDef) and n.name in wanted]
    consts = [n for n in tree.body if isinstance(n, ast.Assign) and any(
        isinstance(t, ast.Name) and t.id == "_SESSION_TTL_SEC" for t in n.targets)]
    assert len(nodes) == len(wanted) and len(consts) == 1, "backend/main.py auth functions not found"
    module = ast.Module(body=consts + nodes, type_ignores=[])
    ns = {"hashlib": hashlib, "hmac": hmac, "secrets": fake_secrets, "time": fake_time,
          "_get_session_signing_key": lambda: signing_key}
    exec(compile(module, path, "exec", flags=__future__.annotations.compiler_flag, dont_inherit=True), ns)
    return ns


def gen_crypto():
    out = {}
    det = DeterministicSecrets("gt-golden-secrets")
    real_secrets = ss.secrets
    ss.secrets = det
    try:
        envelopes = []
        plaintexts = [{}, {"telegram_bot_token": "123:ABC"},
                      {"shioaji_live:shioaji_api_key": "KEY-測試-001", "shioaji_live:shioaji_secret_key": "S" * 70,
                       "shioaji_tw_sim:shioaji_person_id": "A123456789", "telegram_bot_token": ""},
                      {"x": "密鑰" * 50}]
        masters = [("env", "correct horse battery staple"), ("env", "  spaced key 　"), ("env", "主金鑰"),
                   ("file", None), ("file", None)]
        for kind, env in masters:
            if kind == "env":
                master = hashlib.sha256(env.strip().encode("utf-8")).digest()
                key_text = None
            else:
                master = det.token_bytes(32)
                key_text = base64.urlsafe_b64encode(master).decode("ascii") + "\n"
            for pt_obj in plaintexts:
                pt = json.dumps(pt_obj, ensure_ascii=False).encode("utf-8")
                blob = ss._encrypt_bytes(master, pt)
                assert ss._decrypt_bytes(master, blob) == pt
                envelopes.append({"master_kind": kind, "env": env, "key_file": key_text, "master_hex": master.hex(),
                                  "plaintext": pt.decode("utf-8"), "nonce_hex": blob[2:18].hex(),
                                  "file_text": base64.b64encode(blob).decode("ascii")})
        # full SecretsStore round trip in a throw-away directory (never data/)
        saved_env = os.environ.pop("GRIDTRADER_MASTER_KEY", None)
        try:
            with tempfile.TemporaryDirectory(prefix="gt_golden_") as tmp:
                store = ss.SecretsStore(tmp)
                store.save_all({"shioaji_api_key": "LIVE-KEY", "shioaji_secret_key": "LIVE-SECRET"}, scope="shioaji_live")
                store.save_all({"telegram_bot_token": "999:XYZ"}, scope="global")
                with open(os.path.join(tmp, ".gridtrader_secret.key"), encoding="utf-8") as fh:
                    key_file = fh.read()
                with open(os.path.join(tmp, ".gridtrader_secrets.enc"), encoding="utf-8") as fh:
                    enc_file = fh.read()
                loaded = store.load_all(scope="shioaji_live")
                stored_pt = json.dumps(store._load_stored_strict(), ensure_ascii=False)
        finally:
            if saved_env is not None:
                os.environ["GRIDTRADER_MASTER_KEY"] = saved_env
        out["store_roundtrip"] = {"key_file": key_file, "enc_file": enc_file, "plaintext": stored_pt,
                                  "loaded_api_key": loaded["shioaji_api_key"]}
        sub = ss._derive_subkeys(b"k" * 32)
        out["subkeys"] = {"master_hex": (b"k" * 32).hex(), "enc_hex": sub[0].hex(), "mac_hex": sub[1].hex(),
                          "keystream_hex": ss._keystream(sub[0], bytes(range(16)), 100).hex()}
        out["envelopes"] = envelopes
    finally:
        ss.secrets = real_secrets
    fake_time = types.SimpleNamespace(time=lambda: 1765000000.75)
    key = hashlib.sha256(b"session-signing-key").digest()
    ns = load_main_auth(DeterministicSecrets("gt-golden-auth"), fake_time, key)
    settings = lambda h, p="": types.SimpleNamespace(access_pin_hash=h, access_pin=p)  # noqa: E731
    pins = []
    for pin in ("12345678", "Pa55wörd!", "  spaced　", "密碼長度至少八碼"):
        h = ns["_hash_pin"](pin)
        cases = []
        for cand in (pin, " " + pin + " ", pin + "x", "", pin.upper()):
            cases.append({"candidate": cand, "ok": ns["_verify_pin_value"](settings(h), cand)})
        pins.append({"pin": pin, "hash": h, "checks": cases})
    weird = []
    for stored, legacy, cand in (("", "", "anything"), ("", "1234", "1234"), ("", "1234", " 1234 "), ("", "1234", "12345"),
                                 ("pbkdf2_sha256$zz$00", "", "x"), ("pbkdf2_sha256$abc$00", "", "x"),
                                 ("not-a-hash", "", "x"), ("pbkdf2_sha256$only-two", "", "x"),
                                 ("pbkdf2_sha256$aa$bb$cc", "9", "9")):
        weird.append({"stored": stored, "legacy": legacy, "candidate": cand,
                      "ok": ns["_verify_pin_value"](settings(stored, legacy), cand)})
    tokens = []
    for h, p in ((pins[0]["hash"], ""), ("", "legacy-pin"), ("  ", "x"), ("", ""), (" padded-hash ", "")):
        st = settings(h, p)
        tok = ns["_issue_device_session"](st)
        binding = ns["_pin_session_binding"](st)
        checks = []
        if tok:
            exp_s, nonce, sig = tok.split(".")
            variants = {"ok": tok, "padded": "  " + tok + "\n", "bad_sig": exp_s + "." + nonce + "." + sig[:-1] + "0",
                        "bad_nonce": exp_s + "." + nonce + "x." + sig, "two_parts": exp_s + "." + sig,
                        "plus_exp": "+" + tok, "empty_nonce": exp_s + ".." + sig}
            for name, v in variants.items():
                checks.append({"name": name, "token": v, "ok": ns["_verify_device_session"](st, v)})
            other = settings(pins[1]["hash"])
            checks.append({"name": "pin_changed", "token": tok, "ok": ns["_verify_device_session"](other, tok),
                           "binding": ns["_pin_session_binding"](other)})
        tokens.append({"pin_hash": h, "pin": p, "binding": binding, "token": tok, "now_s": 1765000000, "checks": checks})
    expired = ns["_issue_device_session"](settings("h"))
    fake_time.time = lambda: 1765000000.0 + 30 * 86400
    exp_check = ns["_verify_device_session"](settings("h"), expired)
    fake_time.time = lambda: 1765000000.0 + 30 * 86400 - 1
    live_check = ns["_verify_device_session"](settings("h"), expired)
    out.update(pins=pins, pin_weird=weird, tokens=tokens, signing_key_hex=key.hex(),
               expiry={"token": expired, "binding": "h", "now_expired": 1765000000 + 30 * 86400, "ok_expired": exp_check,
                       "now_live": 1765000000 + 30 * 86400 - 1, "ok_live": live_check})
    write("crypto.json", out)
    return (len(envelopes) + 4 + sum(1 + len(p["checks"]) for p in pins) + len(weird)
            + sum(1 + len(t["checks"]) for t in tokens) + 2)


# ============================================================================================ civil time
def gen_civil(r):
    out = []
    lo = utc_ms(dt.datetime(1990, 1, 1, tzinfo=UTC))
    hi = utc_ms(dt.datetime(2036, 1, 1, tzinfo=UTC))
    pts = [r.randrange(lo, hi) for _ in range(3000)]
    for y in range(1990, 2036):
        for d in (mh._nth_weekday(y, 3, 6, 2), mh._nth_weekday(y, 11, 6, 1), mh._nth_weekday(y, 4, 6, 1),
                  mh._last_weekday(y, 10, 6)):
            base = utc_ms(dt.datetime(d.year, d.month, d.day, tzinfo=UTC))
            pts += [base + h * 3600000 + k for h in (5, 6, 7, 8) for k in (-1, 0, 1)]
    for ms in pts:
        ny = from_ms(ms).astimezone(mh.ET_TZ)
        tw = from_ms(ms).astimezone(mh.TW_TZ)
        out.append([ms, ny.strftime("%Y-%m-%dT%H:%M:%S"), int(ny.utcoffset().total_seconds() // 60),
                    bool(ny.dst() and ny.dst().total_seconds() > 0), tw.strftime("%Y-%m-%dT%H:%M:%S"), ny.weekday()])
    walls = []
    for y in (2024, 2026, 2030):
        for d in (mh._nth_weekday(y, 3, 6, 2), mh._nth_weekday(y, 11, 6, 1)):
            for hh, mi in ((0, 30), (1, 30), (2, 30), (3, 30), (9, 30)):
                for fold in (0, 1):
                    local = dt.datetime(d.year, d.month, d.day, hh, mi, fold=fold, tzinfo=mh.ET_TZ)
                    walls.append([local.strftime("%Y-%m-%dT%H:%M:%S"), fold, utc_ms(local.astimezone(UTC))])
    isos = []
    for s in ["2026-12-07T14:32:00+00:00", "2026-12-07T14:32:00Z", "2026-12-07 14:32", "2026-12-07T14:32:00.5+08:00",
              "2026-12-07T14:32:00.123456-0500", "2026-12-07", "2026-12-07T24:00:00", "2026-02-30T00:00:00",
              "2026-12-07T14:32:00+05", "x", "2026-12-07T14:32:00+25:00"]:
        try:
            t = dt.datetime.fromisoformat(s)
            if t.tzinfo is None:
                t = t.replace(tzinfo=UTC)
            isos.append([s, utc_ms(t.replace(microsecond=t.microsecond // 1000 * 1000))])
        except ValueError:
            isos.append([s, None])
    write("civil_time.json", {"instants": out, "walls": walls, "iso": isos})
    return len(out) + len(walls) + len(isos)


# ============================================================================ fixed-point parsing (red-team P1-4)
ROUNDINGS = {"floor": decimal.ROUND_FLOOR, "ceil": decimal.ROUND_CEILING, "half_even": decimal.ROUND_HALF_EVEN,
             "half_up": decimal.ROUND_HALF_UP}
INT64_MIN, INT64_MAX = -(1 << 63), (1 << 63) - 1


def gen_fixed_parse():
    """parse_scaled(text, decimals, mode) against Python's exact Decimal.quantize - incl. 17-digit float reprs
    ("0.30000000000000004"), arbitrarily long digit strings, exact ties and sticky tails.  Expected value = the
    raw int64 (value * 10^decimals rounded), "overflow", or for the exact overload (mode null) "too_many_decimals"."""
    r = random.Random(20261207)
    texts = ["0.30000000000000004", "0.1000000000000000055511151231257827", "2.675", "0.00005", "0.00015",
             "-0.00025", "922337203685477.5807", "922337203685477.58075", "-922337203685477.58085", "0", "-0.0",
             "1.5", "2.5", "-2.5", "0.000000005", "0.0000000050000000001"]
    for _ in range(600):  # shortest float reprs, written without an exponent
        x = r.choice([r.uniform(-1e6, 1e6), r.uniform(-10, 10), r.uniform(0, 1e-3), r.random() * 10 ** r.randint(-9, 12)])
        texts.append(format(D(repr(x)), "f"))
    for _ in range(600):  # long random digit strings with tie-shaped tails
        whole = str(r.randrange(0, 10 ** r.randint(1, 15)))
        frac = "".join(r.choice("0123456789") for _ in range(r.randint(1, 30)))
        if r.random() < 0.3:
            cut = r.randint(0, 8)
            frac = frac[:cut] + "5" + "0" * r.randint(0, 12) + r.choice(["", "", "1"])
        texts.append(("-" if r.random() < 0.4 else "") + whole + "." + frac)
    out = []
    with decimal.localcontext() as ctx:
        ctx.prec = 200  # every intermediate exact (the default 28 digits would round long inputs)
        ctx.traps[decimal.Inexact] = False
        for text in texts:
            for decimals in (0, 2, 4, 8):
                for name, mode in [(None, None)] + list(ROUNDINGS.items()):
                    scaled = D(text).scaleb(decimals)
                    if mode is None:
                        exact = scaled == scaled.to_integral_value()
                        v = int(scaled) if exact else "too_many_decimals"
                    else:
                        v = int(scaled.quantize(D(1), rounding=mode))
                    if isinstance(v, int) and not INT64_MIN <= v <= INT64_MAX:
                        v = "overflow"
                    out.append([text, decimals, name, v if isinstance(v, str) else str(v)])
    write("fixed_parse.json", {"cases": out})
    return len(out)


def main():
    r = random.Random(20261206)
    counts = {
        "tick_lot": gen_tick(r), "fees_tw": gen_fees_tw(r), "fees_us": gen_fees_us(r), "calendar": gen_calendar(),
        "sessions": gen_sessions(r), "settlement": gen_settlement(r), "odd_lot": gen_odd_lot(r),
        "reject_status": gen_reject_status(), "corporate_actions": gen_corporate(), "crypto": gen_crypto(),
        "civil_time": gen_civil(r), "fixed_parse": gen_fixed_parse(),
    }
    total = sum(counts.values())
    lines = ["# M1 golden vectors - known Python-vs-C++ differences", "",
             "Generated by tools/parity/gen_golden.py.  Each entry is an input that sits EXACTLY on a rounding",
             "boundary (half-unit tie, integer floor/ceil edge or exact equality), where Python's binary float",
             "result differs from the exact decimal result; C++ is verified against the exact value.  Every other",
             "vector matches Python bit for bit.  Intentional hardening (not float related) is listed at the end.", "",
             "| group | vector | python | boundary |", "|---|---|---|---|"]
    for g, i, py, why in KNOWN:
        lines.append("| %s | %s | `%s` | %s |" % (g, i, str(py).replace("|", "/"), why.replace("|", "/")))
    lines += ["", "## Intentional hardening", "",
              "* `verify_pin`: ANY non-empty stored hash that is not a well-formed `pbkdf2_sha256$<salt>$<dk>` fails",
              "  CLOSED in C++ - an unknown scheme prefix (red-team P2-2, e.g. `not-a-hash`) as well as a malformed",
              "  pbkdf2 value - where Python falls through to the legacy / no-PIN branch and may accept any",
              "  candidate; covered by crypto.json `pin_weird`.",
              "* `odd_lot_limit_price`: a NEGATIVE book / print age is treated as stale (red-team P1-3); Python",
              "  compares `age <= 180` only.  The golden vectors never contain negative ages.",
              "* `parse_iso8601_utc_ms` takes an explicit `NaiveTz` (red-team P1-3); the golden `iso` vectors are",
              "  checked with `NaiveTz::Utc`, which is exactly Python's `replace(tzinfo=timezone.utc)` convention.",
              "* `bytes.fromhex` whitespace tolerance in PIN salts and Unicode-digit dates are not reproduced",
              "  (never produced by the writers).", ""]
    with open(os.path.join(OUT_DIR, "KNOWN_DIFFERENCES.md"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(lines))
    write("manifest.json", {"generator": "tools/parity/gen_golden.py", "seed": 20261206, "counts": counts,
                            "total": total, "known_differences": len(KNOWN), "python": sys.version.split()[0]})
    print("gen_golden: %d vectors in %d files, %d known float-boundary differences -> %s"
          % (total, len(counts), len(KNOWN), OUT_DIR))
    for k, v in counts.items():
        print("  %-18s %6d" % (k, v))


if __name__ == "__main__":
    main()
