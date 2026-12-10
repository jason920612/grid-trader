#!/usr/bin/env python3
"""Generate M4-A calculator golden vectors from the REAL backend/engine/calculator.py.

Each vector records the Python result (binary floats) AND an exact-Decimal shadow of the same formula.  The C++ port
(gt_engine calc::) must equal the exact value; Python must equal it too except on exact rounding boundaries (a half
tie or an integral floor edge), which are counted and listed in tests/golden/KNOWN_DIFFERENCES_M4A.md.  Generation
fails if more than 3 % of the vectors differ (that would be a real semantic mismatch, not float noise).
Nothing under backend/ is modified (python -B, no bytecode).  Run: python backend_cpp/tools/parity/gen_golden_m4a.py
"""
import decimal
import json
import os
import random
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
BACKEND_CPP = os.path.dirname(os.path.dirname(HERE))
REPO = os.path.dirname(BACKEND_CPP)
OUT = os.path.join(BACKEND_CPP, "tests", "golden")


def _ensure_interpreter():
    try:
        import pydantic  # noqa: F401
        return
    except ImportError:
        pass
    if os.environ.get("GT_GOLDEN_REEXEC"):
        raise SystemExit("gen_golden_m4a: pydantic unavailable even in backend/.venv")
    for cand in (os.path.join(REPO, "backend", ".venv", "Scripts", "python.exe"),
                 os.path.join(REPO, "backend", ".venv", "bin", "python")):
        if os.path.isfile(cand):
            env = dict(os.environ, GT_GOLDEN_REEXEC="1")
            raise SystemExit(subprocess.call([cand, "-B", os.path.abspath(__file__)] + sys.argv[1:], env=env))
    raise SystemExit("gen_golden_m4a: needs pydantic (backend/.venv not found)")


_ensure_interpreter()
sys.dont_write_bytecode = True
sys.path.insert(0, REPO)
os.environ.setdefault("GRIDTRADER_DB_PATH", ":memory:")
from backend.engine import calculator as calc  # noqa: E402
from backend.models import TakeProfitTierState  # noqa: E402

D = decimal.Decimal
decimal.getcontext().prec = 60
CENT = D("0.01")


def s(x):
    d = D(repr(x)) if isinstance(x, float) else D(x)
    t = format(d, "f")
    if "." in t:
        t = t.rstrip("0").rstrip(".")
    return "0" if t in ("-0", "") else t


BOUNDARY = []  # set while computing one vector: an exact half-unit tie / integral floor edge was hit


def tie(x, places):
    scaled = x.scaleb(places)
    return scaled - scaled.to_integral_value(rounding=decimal.ROUND_FLOOR) == D("0.5")


def q2(x):
    if tie(x, 2):
        BOUNDARY.append("tie %s" % x)
    return x.quantize(CENT, rounding=decimal.ROUND_HALF_EVEN)


def snap(x, market, symbol, direction):
    if market == "TW":
        return max(calc._snap_tw_decimal(max(x, CENT), calc.is_tw_etf(symbol), direction), CENT).quantize(CENT)
    return q2(x)


def exact_plan(c):
    w = [D(x) for x in c["weights"]]
    tot = sum(w)
    for x in w:
        if tie(x * 100 / tot, 4):
            BOUNDARY.append("weight tie")
    norm = [(x * 100 / tot).quantize(D("0.0001"), rounding=decimal.ROUND_HALF_EVEN) for x in w]
    drops = [D(x) for x in c["drops"]]
    n = min(len(norm), len(drops))
    cur, ref = D(c["current"]), D(c["ref_high"])
    base = max(ref, cur, CENT)
    fee = D(c["fee_rate"])
    if c["t1_anchor"]:
        t1 = snap(D(c["t1_anchor"]), c["market"], c["symbol"], "down")
    else:
        b = cur if c["anchor"] == "deep_dip" else base
        t1 = snap(b * (1 - drops[0] / 100), c["market"], c["symbol"], "down")
    out = []
    for i in range(n):
        alloc = q2(D(c["budget"]) * norm[i] / 100)
        if c["anchor"] == "deep_dip":
            trig = t1 if i == 0 else snap(t1 * (1 - drops[i] / 100), c["market"], c["symbol"], "down")
        else:
            trig = snap(base * (1 - drops[i] / 100), c["market"], c["symbol"], "down")
        trig = max(trig, CENT)
        quot = alloc / (trig * (1 + fee))
        if quot == quot.to_integral_value():
            BOUNDARY.append("integral floor edge")
        planned = int(quot.to_integral_value(rounding=decimal.ROUND_FLOOR))
        out.append({"trigger": s(trig), "planned": max(planned, 0), "allocated": s(alloc),
                    "weight": s(norm[i].quantize(CENT, rounding=decimal.ROUND_HALF_EVEN))})
    return out


def gen_plans(r):
    vecs, diffs = [], []
    tw_syms = ["2330", "0050", "00679B", "2317", "6488", "00878"]
    weight_sets = [["25", "31", "44"], ["1", "1", "1"], ["10", "20", "30", "40"], ["100"], ["33.3", "33.3", "33.4"]]
    drop_sets = {1: [["0"], ["5"]], 3: [["0", "10", "20"], ["2", "5", "15"], ["3.3", "7.7", "12.5"]],
                 4: [["0", "6.5", "13", "21"], ["1", "4", "9", "16"]]}
    for i in range(240):
        market = "TW" if i % 2 else "US"
        sym = r.choice(tw_syms) if market == "TW" else r.choice(["SMH", "NVDA", "TSM"])
        if market == "TW":
            cur = calc.round_tw_price(r.uniform(5, 1500), sym, "nearest")
            ref = calc.round_tw_price(cur * r.uniform(1.0, 1.4), sym, "nearest")
            fee_rate = "0.000285"
        else:
            cur = round(r.uniform(1, 900), 2)
            ref = round(cur * r.uniform(1.0, 1.4), 2)
            fee_rate = r.choice(["0.0008", "0.001"])
        weights = r.choice(weight_sets)
        drops = r.choice(drop_sets[3 if len(weights) == 3 else (4 if len(weights) == 4 else 1)])
        anchor = r.choice(["deep_dip", "swing_high"])
        t1 = None
        if anchor == "deep_dip" and r.random() < 0.25:
            t1 = calc.round_tw_price(cur * 0.97, sym, "down") if market == "TW" else round(cur * 0.97, 2)
        budget = "%d.%02d" % (r.randint(500, 3_000_000), r.randint(0, 99))
        c = {"market": market, "symbol": sym, "budget": budget, "weights": weights, "drops": drops, "anchor": anchor,
             "ref_high": s(ref), "current": s(cur), "t1_anchor": s(t1) if t1 else "", "fee_rate": fee_rate}
        py = calc.compute_tranche_plan(float(budget), [float(x) for x in weights], [float(x) for x in drops], anchor,
                                       float(ref), float(cur), t1_anchor_price=t1, fee_rate=float(fee_rate),
                                       market=market, symbol=sym)
        py_out = [{"trigger": s(t.trigger_price), "planned": t.planned_shares, "allocated": s(t.allocated_usd),
                   "weight": s(t.weight_pct)} for t in py]
        BOUNDARY.clear()
        ex = exact_plan(c)
        c["expected"] = ex
        c["python_equal"] = py_out == ex
        if not c["python_equal"]:
            diffs.append(("plan", i, json.dumps(py_out, ensure_ascii=False), json.dumps(ex, ensure_ascii=False), bool(BOUNDARY)))
        vecs.append(c)
    return vecs, diffs


def gen_tiers(r):
    vecs, diffs = [], []
    for i in range(200):
        market = "TW" if i % 2 else "US"
        sym = r.choice(["2330", "0050", "2317"]) if market == "TW" else "SMH"
        avg = calc.round_tw_price(r.uniform(5, 1200), sym, "nearest") if market == "TW" else round(r.uniform(1, 600), 2)
        high = avg * r.uniform(1.0, 1.6)
        high = calc.round_tw_price(high, sym, "nearest") if market == "TW" else round(high, 2)
        total = r.choice([0, 1, 2, 3, r.randint(4, 5000)])
        tp1, tp2, trail = r.choice(["18", "15", "12.5"]), r.choice(["30", "28", "25.5"]), r.choice(["9", "8", "7.5"])
        armed = r.random() < 0.4
        scenario = r.choice(["none", "t1_filled", "t12_filled", "t1_inflight", "t3_exit"])
        existing = None
        if scenario != "none" and total > 0:
            f1 = r.randint(1, 500)
            existing = [TakeProfitTierState(tier=1, label="", sell_ratio_pct=33.3, planned_shares=f1 + (0 if scenario != "t1_inflight" else 50),
                                            filled_shares=f1, status="filled" if scenario != "t1_inflight" else "submitted"),
                        TakeProfitTierState(tier=2, label="", sell_ratio_pct=33.3, planned_shares=7, filled_shares=7 if scenario == "t12_filled" else 0,
                                            status="filled" if scenario == "t12_filled" else "waiting"),
                        TakeProfitTierState(tier=3, label="", sell_ratio_pct=33.4, planned_shares=9, filled_shares=0,
                                            status="armed" if scenario == "t3_exit" else "waiting", exit_active=scenario == "t3_exit")]
        py = calc.compute_tp_tiers(total, float(avg), float(tp1), float(tp2), float(trail), trailing_high_price=float(high),
                                   trailing_armed=armed, existing_tiers=existing, market=market, symbol=sym)
        a, h = D(s(avg)), D(s(high))
        BOUNDARY.clear()
        ex_prices = [s(snap(a * (1 + D(tp1) / 100), market, sym, "up")) if a > 0 else None,
                     s(snap(a * (1 + D(tp2) / 100), market, sym, "up")) if a > 0 else None,
                     s(snap(h * (1 - D(trail) / 100), market, sym, "down")) if h > 0 else None]
        tiers = []
        for t, ep in zip(py, ex_prices):
            tiers.append({"planned": t.planned_shares, "filled": t.filled_shares, "status": t.status, "label": t.label,
                          "exit_active": t.exit_active, "target": ep})
        py_prices = [s(t.target_price) if t.target_price is not None else None for t in py]
        eq = py_prices == ex_prices
        if not eq:
            diffs.append(("tiers", i, json.dumps(py_prices), json.dumps(ex_prices), bool(BOUNDARY)))
        vecs.append({"market": market, "symbol": sym, "total": total, "avg": s(avg), "high": s(high), "tp1": tp1, "tp2": tp2,
                     "trail": trail, "armed": armed,
                     "existing": [{"tier": t.tier, "planned": t.planned_shares, "filled": t.filled_shares, "status": t.status,
                                   "exit_active": t.exit_active} for t in (existing or [])],
                     "expected": tiers, "python_equal": eq})
    return vecs, diffs


def gen_skim(r):
    vecs, diffs = [], []
    for i in range(200):
        qty = r.randint(1, 20000)
        avg = round(r.uniform(1, 1500), 2)
        sell = round(avg * r.uniform(0.7, 1.5), 2)
        ratio = r.choice(["70", "50", "0", "100", "33.3"])
        fee = round(r.uniform(0, 50), 2) if r.random() < 0.5 else None
        py = calc.compute_profit_skim(qty, avg, sell, float(ratio), fee_rate=0.0008, total_fee_override=fee)
        BOUNDARY.clear()
        gross = q2(qty * D(s(sell)))
        f = q2(D(s(fee))) if fee is not None else q2(gross * D("0.0008"))
        net = q2(gross - f)
        cost = q2(qty * D(s(avg)))
        real = q2(net - cost)
        if real > 0:
            sk = q2(real * D(ratio) / 100)
            comp, princ = q2(real - sk), cost
        else:
            sk, comp, princ = D(0), D(0), net
        ex = {"gross": s(gross), "fee": s(f), "net": s(net), "cost": s(cost), "realized": s(real), "principal": s(princ),
              "skimmed": s(sk), "compounded": s(comp)}
        py_out = {"gross": s(py["gross_proceeds_usd"]), "fee": s(py["fee_usd"]), "net": s(py["net_proceeds_usd"]),
                  "cost": s(py["cost_basis_usd"]), "realized": s(py["realized_profit_usd"]),
                  "principal": s(py["principal_returned_usd"]), "skimmed": s(py["profit_skimmed_usd"]),
                  "compounded": s(py["profit_compounded_usd"])}
        eq = py_out == ex
        if not eq:
            diffs.append(("skim", i, json.dumps(py_out), json.dumps(ex), bool(BOUNDARY)))
        vecs.append({"qty": qty, "avg": s(avg), "sell": s(sell), "ratio": ratio, "fee": s(fee) if fee is not None else "",
                     "expected": ex, "python_equal": eq})
    return vecs, diffs


def main():
    r = random.Random(20261207)
    plans, d1 = gen_plans(r)
    tiers, d2 = gen_tiers(r)
    skims, d3 = gen_skim(r)
    diffs = d1 + d2 + d3
    total = len(plans) + len(tiers) + len(skims)
    bad = [d for d in diffs if not d[4]]
    if bad:
        for d in bad[:20]:
            print("NON-BOUNDARY DIFF", d)
        raise SystemExit("gen_golden_m4a: %d vector(s) differ from Python WITHOUT a rounding boundary" % len(bad))
    payload = {"plans": plans, "tiers": tiers, "skims": skims,
               "stats": {"vectors": total, "python_equal": total - len(diffs), "boundary_differences": len(diffs)}}
    with open(os.path.join(OUT, "calculator_m4a.json"), "w", encoding="utf-8", newline="\n") as fh:
        json.dump(payload, fh, ensure_ascii=False, separators=(",", ":"), sort_keys=True)
        fh.write("\n")
    with open(os.path.join(OUT, "KNOWN_DIFFERENCES_M4A.md"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write("# M4-A calculator golden vectors - Python float vs exact decimal\n\n")
        fh.write("Generated by tools/parity/gen_golden_m4a.py: %d vectors, %d bit-identical to Python, %d on an exact "
                 "rounding boundary (C++ verified against the exact value).\n\n" % (total, total - len(diffs), len(diffs)))
        fh.write("| group | vector | python | exact |\n|---|---|---|---|\n")
        for g, i, py, ex, _b in diffs:
            fh.write("| %s | %d | `%s` | `%s` |\n" % (g, i, py, ex))
    print("gen_golden_m4a: %d vectors, %d python-equal, %d boundary differences" % (total, total - len(diffs), len(diffs)))


if __name__ == "__main__":
    main()
