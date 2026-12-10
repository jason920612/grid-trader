#!/usr/bin/env python3
"""Generate tests/golden/synth_kbars.json from the REAL backend/brokers/paper.py MarketDataProvider (offline).

Vectors (all produced by the Python reference itself, enable_live_yahoo=False, zero network):
  fallback   _fallback_quote for every symbol of WATCHLIST_CATALOG, TW_WATCHLIST_CATALOG,
             ETF_CONSTITUENT_FALLBACK_QUOTES and TW_ETF_CONSTITUENT_FALLBACK_QUOTES (+ unknown symbols), queried in BOTH
             markets (a TW symbol asked on the US provider must fall to 100 / 120 / 80 and vice versa)
  synth      synthetic daily K-bars with a pinned "today" (datetime monkeypatched inside paper.py's namespace only):
               direct    get_simulated_kbars_direct(sym, days, apply_override=False)
               kbars     get_kbars_with_source(sym, days)              -> source "simulated"
               override  set_override(sym, p) then get_kbars_with_source(sym, days) (quote target = override, last bar
                         widened) + the overridden quote itself
  trig       math.sin / math.cos bit patterns for the argument families the generator uses (diagnostic: the C++ port is
             correctly rounded, Windows' UCRT libm is not always, so these may differ by 1 ulp)
The C++ test (tests/unit/test_m4c_synth.cpp) requires every fallback field and every bar field to be identical.
Nothing under backend/ is modified (python -B, no bytecode).  Run: python backend_cpp/tools/parity/gen_golden_synth.py
"""
import decimal
import hashlib
import json
import math
import os
import struct
import subprocess
import sys
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
BACKEND_CPP = os.path.dirname(os.path.dirname(HERE))
REPO = os.path.dirname(BACKEND_CPP)
OUT = os.path.join(BACKEND_CPP, "tests", "golden", "synth_kbars.json")


def _ensure_interpreter():
    try:
        import pydantic  # noqa: F401
        return
    except ImportError:
        pass
    if os.environ.get("GT_GOLDEN_REEXEC"):
        raise SystemExit("gen_golden_synth: pydantic unavailable even in backend/.venv")
    for cand in (os.path.join(REPO, "backend", ".venv", "Scripts", "python.exe"),
                 os.path.join(REPO, "backend", ".venv", "bin", "python")):
        if os.path.isfile(cand):
            env = dict(os.environ, GT_GOLDEN_REEXEC="1")
            raise SystemExit(subprocess.call([cand, "-I", "-B", os.path.abspath(__file__)] + sys.argv[1:], env=env))
    raise SystemExit("gen_golden_synth: needs pydantic (backend/.venv not found)")


_ensure_interpreter()
sys.dont_write_bytecode = True
sys.path.insert(0, REPO)
os.environ.setdefault("GRIDTRADER_DB_PATH", ":memory:")
from backend.brokers import paper  # noqa: E402
from backend.engine import etf_themes  # noqa: E402

D = decimal.Decimal


def s(x):
    t = format(D(repr(float(x))), "f")
    if "." in t:
        t = t.rstrip("0").rstrip(".")
    return "0" if t in ("-0", "") else t


def bits(x):
    return "%016x" % struct.unpack("<Q", struct.pack("<d", x))[0]


class _FixedDateTime(datetime):
    pinned = None

    @classmethod
    def now(cls, tz=None):
        return cls.pinned if tz is not None else cls.pinned.replace(tzinfo=None)


paper.datetime = _FixedDateTime  # only paper.py's module global; the real datetime class is untouched
NOWS = [datetime(2026, 12, 7, 15, 0, tzinfo=timezone.utc),   # Monday
        datetime(2026, 3, 7, 3, 0, tzinfo=timezone.utc)]     # Saturday


def ms(dt):
    return int(dt.timestamp()) * 1000


def quote_json(q):
    return {"price": s(q.price), "prev_close": s(q.prev_close), "change_pct": s(q.change_pct),
            "high_52w": s(q.high_52w), "low_52w": s(q.low_52w), "drawdown_pct": s(q.drawdown_pct),
            "source": q.source, "is_override": q.is_override, "is_stale": q.is_stale,
            "high_52w_is_live": q.high_52w_is_live}


def bars_json(bars):
    return [[b.time, s(b.open), s(b.high), s(b.low), s(b.close), b.volume] for b in bars]


def provider(market):
    return paper.MarketDataProvider(enable_live_yahoo=False, allow_overrides=True, market=market)


def main():
    us_etf = etf_themes.ETF_CONSTITUENT_FALLBACK_QUOTES
    tw_etf = etf_themes.TW_ETF_CONSTITUENT_FALLBACK_QUOTES
    overlap = set(us_etf) & set(tw_etf)
    assert not overlap, "US / TW constituent tables overlap (the C++ TW hook relies on disjointness): %s" % overlap
    unknown = ["XYZ", "BRK.B", "9999", "ZZZZ"]
    for u in unknown:
        assert u not in us_etf and u not in tw_etf and u not in paper.WATCHLIST_CATALOG \
            and u not in paper.TW_WATCHLIST_CATALOG
    every = list(dict.fromkeys(list(paper.WATCHLIST_CATALOG) + list(paper.TW_WATCHLIST_CATALOG) + list(us_etf)
                               + list(tw_etf) + unknown))

    _FixedDateTime.pinned = NOWS[0]
    fallback = []
    for market in ("US", "TW"):
        md = provider(market)
        for sym in every:
            row = {"market": market, "symbol": sym}
            row.update(quote_json(md._fallback_quote(sym)))
            fallback.append(row)

    us_syms = ["SMH", "GRID", "QQQM", "TSLA", "SGOV", "CIBR", "NVDA", "AVGO", "LMT", "GEV", "PANW", "NEE", "XYZ", "BRK.B"]
    tw_syms = ["2330", "0050", "0056", "00878", "00679B", "2454"] + list(tw_etf)[:5] + ["9999", "ZZZZ"]
    for sym in us_syms[6:12]:
        assert sym in us_etf, sym
    cases = []

    def add(mode, market, sym, days, now_i, override=None):
        _FixedDateTime.pinned = NOWS[now_i]
        md = provider(market)
        case = {"mode": mode, "market": market, "symbol": sym, "days": days, "now_ms": ms(NOWS[now_i])}
        if mode == "direct":
            bars = md.get_simulated_kbars_direct(sym, days, apply_override=False)
        elif mode == "kbars":
            bars, src = md.get_kbars_with_source(sym, days)
            assert src == "simulated", src
        else:
            md.set_override(sym, override)
            case["override"] = repr(override)
            case["quote"] = quote_json(md.get_quote(sym))
            bars, src = md.get_kbars_with_source(sym, days)
            assert src == "simulated", src
        case["bars"] = bars_json(bars)
        cases.append(case)

    for market, syms in (("US", us_syms), ("TW", tw_syms)):
        for k, sym in enumerate(syms):
            for days in (30, 120, 450):
                add("direct", market, sym, days, (k + days) % 2)
    for market, sym in (("US", "SMH"), ("TW", "2330"), ("US", "NVDA"), ("TW", "9999")):
        for days in (0, 1, 2, 2500):
            add("direct", market, sym, days, 0)
        add("kbars", market, sym, 120, 1)
        add("kbars", market, sym, 0, 0)
    for market, sym, ov in (("US", "TSLA", 123.455), ("US", "XYZ", 87.125), ("TW", "2330", 998.765),
                            ("TW", "0056", 41.0), ("US", "SGOV", 0.004)):
        for days in (30, 120):
            add("override", market, sym, days, days // 30 % 2, ov)

    # trig diagnostics: the argument families of _synthetic_kbars
    args = []
    for i in range(0, 2500, 7):
        args += [i * 0.42 + (i % 17), i * 1.13 + (i % 31)]
    for sym in us_syms + tw_syms:
        seed = int(hashlib.sha256(sym.encode()).hexdigest()[:8], 16)
        args += [float(i + seed) for i in range(0, 2500, 97)]
    for d in (30, 120, 450, 2500):
        pk = int(d * 0.62)
        args += [(i / max(pk, 1)) * math.pi / 2 for i in range(0, pk + 1, max(pk // 40, 1))]
    trig = [[bits(a), bits(math.sin(a)), bits(math.cos(a))] for a in args]

    doc = {"generator": "tools/parity/gen_golden_synth.py", "python": sys.version.split()[0],
           "fallback": fallback, "synth": cases, "trig": trig}
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        json.dump(doc, f, ensure_ascii=False, separators=(",", ":"))
        f.write("\n")
    nbars = sum(len(c["bars"]) for c in cases)
    print("wrote %s: %d fallback quotes, %d synth cases (%d bars), %d trig vectors"
          % (OUT, len(fallback), len(cases), nbars, len(trig)))


if __name__ == "__main__":
    main()
