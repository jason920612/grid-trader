"""Historical 5-year Wide-Grid & Core-DCA Backtester for GridTrader.

Uses real Yahoo Finance daily OHLCV bars (2021-12 -> 2026-12) and reuses
the exact whole-share inverted-pyramid calculator, 3-tier TP/Trailing splitter,
70% profit skimming, and SinoPac 0.08% + FINRA TAF fee engine from calculator.py.
"""

from __future__ import annotations

import datetime
import json
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Optional

import httpx

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from backend.engine.calculator import (
    compute_order_fees,
    compute_profit_skim,
    compute_tp_tiers,
    compute_tranche_plan,
)

SYMBOLS = ["SMH", "GRID", "QQQM", "ITA", "PAVE", "CIBR", "TSLA", "SPCX", "SGOV"]
WIDE_GRID_SYMBOLS = ["SMH", "GRID", "QQQM", "ITA", "PAVE", "CIBR"]

DROP_PROFILES = {
    "緊密 (5/10/17%)": [5.0, 10.0, 17.0],
    "標準 (6/13/21%)": [6.0, 13.0, 21.0],
    "寬幅 (8/15/24%)": [8.0, 15.0, 24.0],
    "深跌 (10/18/28%)": [10.0, 18.0, 28.0],
}

TP_PROFILES = {
    "快週轉 (12/22/-7%)": (12.0, 22.0, 7.0),
    "標準波段 (15/28/-8%)": (15.0, 28.0, 8.0),
    "寬波段 (18/30/-9%)": (18.0, 30.0, 9.0),
    "超寬趨勢 (20/35/-10%)": (20.0, 35.0, 10.0),
}


@dataclass
class Bar:
    date: str
    open: float
    high: float
    low: float
    close: float
    volume: int


def fetch_bars(symbol: str, range_str: str = "5y") -> tuple[str, list[Bar]]:
    headers = {"User-Agent": "Mozilla/5.0"}
    with httpx.Client(headers=headers, timeout=20.0) as cli:
        r = cli.get(
            f"https://query1.finance.yahoo.com/v8/finance/chart/{symbol}",
            params={"range": range_str, "interval": "1d"},
        )
        r.raise_for_status()
        res = r.json()["chart"]["result"][0]
        meta = res["meta"]
        name = meta.get("shortName") or symbol
        ts = res.get("timestamp") or []
        q = res["indicators"]["quote"][0]
        opens, highs, lows, closes, vols = (
            q["open"],
            q["high"],
            q["low"],
            q["close"],
            q["volume"],
        )
        dedup: dict[str, Bar] = {}
        for i, t in enumerate(ts):
            o, h, l, c = opens[i], highs[i], lows[i], closes[i]
            if None in (o, h, l, c) or c <= 0:
                continue
            d = datetime.datetime.fromtimestamp(t, tz=datetime.timezone.utc).strftime("%Y-%m-%d")
            dedup[d] = Bar(
                date=d,
                open=round(float(o), 4),
                high=round(float(h), 4),
                low=round(float(l), 4),
                close=round(float(c), 4),
                volume=int(vols[i] or 0),
            )
        bars = [dedup[k] for k in sorted(dedup.keys())]
        return name, bars


def simulate_wide_grid(
    symbol: str,
    bars: list[Bar],
    budget_usd: float,
    buy_drops_pct: list[float],
    tp1_pct: float,
    tp2_pct: float,
    trailing_stop_pct: float,
    tranche_weights: Optional[list[float]] = None,
    skim_ratio_pct: float = 70.0,
    fee_rate_pct: float = 0.08,
    idle_cash_apy: float = 0.0,
    start_idx: int = 0,
    end_idx: Optional[int] = None,
    immediate_first_buy: bool = False,
) -> dict[str, Any]:
    """Run conservative daily OHLCV simulation of GridTrader wide-grid strategy."""
    weights = tranche_weights or [25.0, 31.0, 44.0]
    fee_rate = fee_rate_pct / 100.0
    sub = bars[start_idx:end_idx]
    if len(sub) < 10:
        raise ValueError(f"Not enough bars for {symbol}")

    # Account state (isolated pool for this bot)
    working_cash = budget_usd  # Principal + compounded retained profit
    skimmed_cash = 0.0  # Realized profits extracted to cashflow pool
    idle_interest_earned = 0.0
    daily_idle_rate = idle_cash_apy / 252.0

    total_shares = 0
    avg_cost = 0.0
    reference_high = sub[0].open
    trailing_high = 0.0
    trailing_armed = False
    cycle_count = 1
    completed_cycles = 0
    buy_fills = 0
    sell_fills = 0
    total_fees_usd = 0.0
    monthly_vol: dict[str, float] = {}

    anchor_mode = "deep_dip" if immediate_first_buy else "swing_high"
    init_drops = [0.0, buy_drops_pct[1], buy_drops_pct[2]] if immediate_first_buy else list(buy_drops_pct)
    tranches = compute_tranche_plan(
        budget_usd=working_cash,
        tranche_weights=weights,
        buy_drops_pct=init_drops,
        anchor_mode=anchor_mode,
        reference_high=reference_high,
        current_price=sub[0].open,
        fee_rate=fee_rate,
    )
    tp_tiers = compute_tp_tiers(0, 0.0, tp1_pct, tp2_pct, trailing_stop_pct)

    # Track equity curve, drawdown, underwater days, and capital utilization
    peak_equity = budget_usd
    max_dd_pct = 0.0
    underwater_days = 0
    max_underwater_days = 0
    holding_days = 0
    invested_ratio_sum = 0.0
    equity_curve: list[tuple[str, float]] = []

    # Buy & Hold benchmark (deploy 100% whole shares on day 0 open)
    bh_shares = int(budget_usd // (sub[0].open * (1.0 + fee_rate)))
    bh_buy_fee = compute_order_fees("BUY", bh_shares, sub[0].open, promo_fee_rate_pct=fee_rate_pct)
    bh_leftover = budget_usd - bh_buy_fee.net_settlement_usd
    bh_peak = budget_usd
    bh_max_dd = 0.0

    for idx, bar in enumerate(sub):
        ym = bar.date[:7]

        # Accrue idle cash yield on uninvested working cash (if enabled, e.g. SGOV ~4%)
        if daily_idle_rate > 0 and working_cash > 0:
            interest = working_cash * daily_idle_rate
            idle_interest_earned += interest
            skimmed_cash += interest  # Treat SGOV monthly dividend as cashflow

        # 1) When flat in swing_high mode, trail reference_high upward with new highs
        if total_shares == 0 and anchor_mode == "swing_high" and bar.open > reference_high:
            reference_high = bar.open
            tranches = compute_tranche_plan(
                budget_usd=working_cash,
                tranche_weights=weights,
                buy_drops_pct=buy_drops_pct,
                anchor_mode="swing_high",
                reference_high=reference_high,
                current_price=bar.open,
                fee_rate=fee_rate,
            )

        bought_today = False
        # 2) Evaluate Buy Tranches (at most 1 tranche per day, conservative)
        for ti, tr in enumerate(tranches):
            if tr.status != "waiting" or tr.planned_shares <= 0:
                continue
            if anchor_mode == "deep_dip" and ti > 0 and tranches[0].status != "filled":
                break
            if bar.low <= tr.trigger_price:
                fill_p = round(min(bar.open, tr.trigger_price), 2)
                # Ensure we can afford whole shares within current working_cash
                qty = tr.planned_shares
                while qty > 0:
                    f = compute_order_fees(
                        "BUY",
                        qty,
                        fill_p,
                        monthly_used_before_usd=monthly_vol.get(ym, 0.0),
                        promo_fee_rate_pct=fee_rate_pct,
                    )
                    if working_cash >= f.net_settlement_usd:
                        break
                    qty -= 1
                if qty > 0:
                    f = compute_order_fees(
                        "BUY",
                        qty,
                        fill_p,
                        monthly_used_before_usd=monthly_vol.get(ym, 0.0),
                        promo_fee_rate_pct=fee_rate_pct,
                    )
                    working_cash = round(working_cash - f.net_settlement_usd, 2)
                    total_fees_usd += f.total_fees_usd
                    monthly_vol[ym] = round(monthly_vol.get(ym, 0.0) + f.gross_order_value_usd, 2)

                    prev_cost = total_shares * avg_cost
                    total_shares += qty
                    avg_cost = round((prev_cost + qty * fill_p) / total_shares, 4)
                    trailing_high = max(trailing_high, fill_p)
                    tr.status = "filled"
                    tr.filled_shares = qty
                    tr.fill_price = fill_p
                    buy_fills += 1
                    bought_today = True

                    # Re-anchor waiting T2/T3 in deep_dip mode after T1 fills
                    if ti == 0 and anchor_mode == "deep_dip":
                        recalc = compute_tranche_plan(
                            budget_usd=working_cash + f.net_settlement_usd,
                            tranche_weights=weights,
                            buy_drops_pct=init_drops,
                            anchor_mode="deep_dip",
                            reference_high=reference_high,
                            current_price=fill_p,
                            t1_anchor_price=fill_p,
                            fee_rate=fee_rate,
                        )
                        for j in range(1, min(len(tranches), len(recalc))):
                            if tranches[j].status == "waiting":
                                tranches[j].trigger_price = recalc[j].trigger_price
                                tranches[j].planned_shares = recalc[j].planned_shares

                    tp_tiers = compute_tp_tiers(
                        total_shares=total_shares,
                        avg_cost=avg_cost,
                        tp1_pct=tp1_pct,
                        tp2_pct=tp2_pct,
                        trailing_stop_pct=trailing_stop_pct,
                        trailing_high_price=trailing_high,
                        trailing_armed=trailing_armed,
                        existing_tiers=tp_tiers,
                    )
                break

        # 3) Evaluate Sell Take-Profit Tiers & Trailing Stop (skip same day as buy to avoid intraday look-ahead)
        if not bought_today and total_shares > 0 and avg_cost > 0 and len(tp_tiers) >= 3:
            t1, t2, t3 = tp_tiers[0], tp_tiers[1], tp_tiers[2]

            def do_sell(tier_obj, qty_to_sell: int, sell_p: float) -> None:
                nonlocal working_cash, skimmed_cash, total_shares, avg_cost, total_fees_usd
                nonlocal trailing_high, trailing_armed, cycle_count, completed_cycles
                nonlocal reference_high, anchor_mode, tranches, tp_tiers, sell_fills

                qty_eff = min(qty_to_sell, total_shares)
                if qty_eff <= 0:
                    return
                f = compute_order_fees(
                    "SELL",
                    qty_eff,
                    sell_p,
                    monthly_used_before_usd=monthly_vol.get(ym, 0.0),
                    promo_fee_rate_pct=fee_rate_pct,
                )
                skim = compute_profit_skim(
                    shares_sold=qty_eff,
                    avg_cost=avg_cost,
                    sell_price=sell_p,
                    skim_ratio_pct=skim_ratio_pct,
                    fee_rate=fee_rate,
                    total_fee_override=f.total_fees_usd,
                )
                total_fees_usd += f.total_fees_usd
                monthly_vol[ym] = round(monthly_vol.get(ym, 0.0) + f.gross_order_value_usd, 2)
                working_cash = round(
                    working_cash + skim["principal_returned_usd"] + skim["profit_compounded_usd"], 2
                )
                skimmed_cash = round(skimmed_cash + skim["profit_skimmed_usd"], 2)
                total_shares = max(total_shares - qty_eff, 0)
                tier_obj.status = "filled"
                tier_obj.filled_shares = qty_eff
                tier_obj.fill_price = sell_p
                sell_fills += 1

                if total_shares == 0:
                    completed_cycles += 1
                    cycle_count += 1
                    new_high = round(max(bar.high, trailing_high, sell_p), 2)
                    avg_cost = 0.0
                    trailing_high = 0.0
                    trailing_armed = False
                    reference_high = new_high
                    anchor_mode = "swing_high"
                    tranches = compute_tranche_plan(
                        budget_usd=working_cash,
                        tranche_weights=weights,
                        buy_drops_pct=buy_drops_pct,
                        anchor_mode="swing_high",
                        reference_high=new_high,
                        current_price=bar.close,
                        fee_rate=fee_rate,
                    )
                    tp_tiers = compute_tp_tiers(0, 0.0, tp1_pct, tp2_pct, trailing_stop_pct)
                else:
                    t1_done_now = tp_tiers[0].status == "filled" or tp_tiers[0].planned_shares == 0
                    t2_done_now = tp_tiers[1].status == "filled" or tp_tiers[1].planned_shares == 0
                    if t1_done_now and t2_done_now:
                        trailing_armed = True
                        trailing_high = max(trailing_high, bar.high, sell_p)
                    tp_tiers = compute_tp_tiers(
                        total_shares=total_shares,
                        avg_cost=avg_cost,
                        tp1_pct=tp1_pct,
                        tp2_pct=tp2_pct,
                        trailing_stop_pct=trailing_stop_pct,
                        trailing_high_price=trailing_high,
                        trailing_armed=trailing_armed,
                        existing_tiers=tp_tiers,
                    )

            # Tier 1
            if t1.status == "waiting" and t1.planned_shares > 0 and t1.target_price and bar.high >= t1.target_price:
                fill_p = round(max(bar.open, t1.target_price), 2)
                do_sell(t1, t1.planned_shares, fill_p)
            # Tier 2
            elif (
                (t1.status == "filled" or t1.planned_shares == 0)
                and t2.status == "waiting"
                and t2.planned_shares > 0
                and t2.target_price
                and bar.high >= t2.target_price
            ):
                fill_p = round(max(bar.open, t2.target_price), 2)
                do_sell(t2, t2.planned_shares, fill_p)
            # Tier 3 Trailing Stop (conservative: check against prior trailing_high first!)
            elif trailing_armed and t3.status == "armed" and t3.planned_shares > 0:
                stop_line = round(trailing_high * (1.0 - trailing_stop_pct / 100.0), 2)
                if bar.open <= stop_line:
                    do_sell(t3, total_shares, round(bar.open, 2))
                elif bar.low <= stop_line:
                    do_sell(t3, total_shares, stop_line)
                else:
                    # Survived today -> advance trailing high with today's high
                    trailing_high = max(trailing_high, bar.high)
                    t3.target_price = round(trailing_high * (1.0 - trailing_stop_pct / 100.0), 2)

        # Update trailing_high & swing_high at end of bar
        if total_shares > 0:
            holding_days += 1
            if not trailing_armed:
                trailing_high = max(trailing_high, bar.high)
        elif anchor_mode == "swing_high" and bar.high > reference_high:
            reference_high = bar.high
            tranches = compute_tranche_plan(
                budget_usd=working_cash,
                tranche_weights=weights,
                buy_drops_pct=buy_drops_pct,
                anchor_mode="swing_high",
                reference_high=reference_high,
                current_price=bar.close,
                fee_rate=fee_rate,
            )

        # Mark-to-market total equity (working cash + holdings + extracted skimmed cash)
        pos_val = total_shares * bar.close
        equity = working_cash + pos_val + skimmed_cash
        equity_curve.append((bar.date, round(equity, 2)))
        invested_ratio_sum += pos_val / max(working_cash + pos_val, 1.0)

        if equity >= peak_equity:
            peak_equity = equity
            underwater_days = 0
        else:
            dd = ((equity - peak_equity) / peak_equity) * 100.0
            if dd < max_dd_pct:
                max_dd_pct = dd
            underwater_days += 1
            if underwater_days > max_underwater_days:
                max_underwater_days = underwater_days

        # Buy & Hold equity & drawdown
        bh_eq = bh_leftover + bh_shares * bar.close
        if bh_eq > bh_peak:
            bh_peak = bh_eq
        else:
            b_dd = ((bh_eq - bh_peak) / bh_peak) * 100.0
            if b_dd < bh_max_dd:
                bh_max_dd = b_dd

    years = len(sub) / 252.0
    final_pos_val = round(total_shares * sub[-1].close, 2)
    final_equity = round(working_cash + final_pos_val + skimmed_cash, 2)
    total_return_pct = round(((final_equity - budget_usd) / budget_usd) * 100.0, 2)
    cagr_pct = round(((final_equity / budget_usd) ** (1.0 / max(years, 0.05)) - 1.0) * 100.0, 2)
    annual_cashflow_usd = round(skimmed_cash / max(years, 0.05), 2)
    annual_cashflow_yield_pct = round((annual_cashflow_usd / budget_usd) * 100.0, 2)

    bh_final = round(bh_leftover + bh_shares * sub[-1].close, 2)
    bh_ret_pct = round(((bh_final - budget_usd) / budget_usd) * 100.0, 2)
    bh_cagr_pct = round(((bh_final / budget_usd) ** (1.0 / max(years, 0.05)) - 1.0) * 100.0, 2)

    max_month_vol = max(monthly_vol.values()) if monthly_vol else 0.0
    avg_invested_pct = round((invested_ratio_sum / len(sub)) * 100.0, 1)

    return {
        "symbol": symbol,
        "start_date": sub[0].date,
        "end_date": sub[-1].date,
        "trading_days": len(sub),
        "years": round(years, 2),
        "budget_usd": budget_usd,
        "final_equity_usd": final_equity,
        "skimmed_cash_usd": round(skimmed_cash, 2),
        "idle_interest_usd": round(idle_interest_earned, 2),
        "ending_working_cash_usd": round(working_cash, 2),
        "ending_position_usd": final_pos_val,
        "ending_shares": total_shares,
        "total_return_pct": total_return_pct,
        "cagr_pct": cagr_pct,
        "annual_cashflow_usd": annual_cashflow_usd,
        "annual_cashflow_yield_pct": annual_cashflow_yield_pct,
        "max_drawdown_pct": round(max_dd_pct, 2),
        "max_underwater_days": max_underwater_days,
        "completed_cycles": completed_cycles,
        "buy_fills": buy_fills,
        "sell_fills": sell_fills,
        "avg_invested_pct": avg_invested_pct,
        "total_fees_usd": round(total_fees_usd, 2),
        "max_monthly_volume_usd": round(max_month_vol, 2),
        "bh_final_usd": bh_final,
        "bh_return_pct": bh_ret_pct,
        "bh_cagr_pct": bh_cagr_pct,
        "bh_max_drawdown_pct": round(bh_max_dd, 2),
    }


def run_all() -> dict[str, Any]:
    data: dict[str, list[Bar]] = {}
    names: dict[str, str] = {}
    for sym in SYMBOLS:
        nm, bars = fetch_bars(sym, "5y")
        names[sym] = nm
        data[sym] = bars

    per_etf_budget = 18574.0  # Half of $37,148 wide-grid pool (50% of $74,296)

    # 1. Full 16-combination parameter grid sweep for SMH, GRID, QQQM (0% idle cash & 4% SGOV idle cash)
    grid_sweep: dict[str, list[dict[str, Any]]] = {}
    for sym in ["SMH", "GRID", "QQQM"]:
        rows = []
        for d_label, drops in DROP_PROFILES.items():
            for tp_label, (tp1, tp2, trl) in TP_PROFILES.items():
                r0 = simulate_wide_grid(
                    sym, data[sym], per_etf_budget, drops, tp1, tp2, trl, idle_cash_apy=0.0
                )
                r4 = simulate_wide_grid(
                    sym, data[sym], per_etf_budget, drops, tp1, tp2, trl, idle_cash_apy=0.04
                )
                rows.append({
                    "drop_label": d_label,
                    "tp_label": tp_label,
                    "drops": drops,
                    "tp": [tp1, tp2, trl],
                    "no_idle": r0,
                    "with_sgov_4pct": r4,
                })
        grid_sweep[sym] = rows

    # 2. All 6 candidate ETFs head-to-head on recommended standard & aggressive params
    etf_comparison = []
    for sym in WIDE_GRID_SYMBOLS:
        # Standard (6/13/21%, 15/28/-8%) & Wide (8/15/24%, 18/30/-9%)
        std_r = simulate_wide_grid(
            sym, data[sym], per_etf_budget, [6.0, 13.0, 21.0], 15.0, 28.0, 8.0, idle_cash_apy=0.0
        )
        std_sgov = simulate_wide_grid(
            sym, data[sym], per_etf_budget, [6.0, 13.0, 21.0], 15.0, 28.0, 8.0, idle_cash_apy=0.04
        )
        fast_r = simulate_wide_grid(
            sym, data[sym], per_etf_budget, [6.0, 13.0, 21.0], 12.0, 22.0, 7.0, idle_cash_apy=0.0
        )
        # 2022 Bear Market Stress Test (2021-12-03 -> 2023-12-29)
        bear_end = next((i for i, b in enumerate(data[sym]) if b.date >= "2024-01-01"), len(data[sym]))
        bear_r = simulate_wide_grid(
            sym, data[sym], per_etf_budget, [6.0, 13.0, 21.0], 15.0, 28.0, 8.0, end_idx=bear_end
        )
        # Recent 2Y (2024-12-02 -> 2026-12-02)
        rec_start = next((i for i, b in enumerate(data[sym]) if b.date >= "2024-12-01"), 0)
        rec_r = simulate_wide_grid(
            sym, data[sym], per_etf_budget, [6.0, 13.0, 21.0], 15.0, 28.0, 8.0, start_idx=rec_start
        )
        etf_comparison.append({
            "symbol": sym,
            "name": names[sym],
            "latest_price": data[sym][-1].close,
            "high_52w": round(max(b.high for b in data[sym][-252:]), 2),
            "low_52w": round(min(b.low for b in data[sym][-252:]), 2),
            "std_5y": std_r,
            "std_5y_sgov": std_sgov,
            "fast_5y": fast_r,
            "bear_2022_2023": bear_r,
            "recent_2y": rec_r,
        })

    # 3. Rolling Start-Date Robustness (every 21 trading days across first 4 years = ~48 cohorts!)
    rolling_stats: dict[str, Any] = {}
    for sym, drops, tp in [
        ("SMH", [8.0, 15.0, 24.0], (18.0, 30.0, 9.0)),
        ("SMH", [6.0, 13.0, 21.0], (15.0, 28.0, 8.0)),
        ("GRID", [6.0, 13.0, 21.0], (15.0, 28.0, 8.0)),
        ("GRID", [6.0, 13.0, 21.0], (12.0, 22.0, 7.0)),
        ("QQQM", [6.0, 13.0, 21.0], (12.0, 22.0, 7.0)),
        ("QQQM", [6.0, 13.0, 21.0], (15.0, 28.0, 8.0)),
    ]:
        key = f"{sym} ({'/'.join(str(int(x)) for x in drops)}% | {int(tp[0])}/{int(tp[1])}/-{int(tp[2])}%)"
        cohorts = []
        bars_s = data[sym]
        for s_idx in range(0, len(bars_s) - 252, 21):
            res = simulate_wide_grid(
                sym, bars_s, per_etf_budget, drops, tp[0], tp[1], tp[2], start_idx=s_idx, end_idx=s_idx + 252
            )
            cohorts.append(res)
        yields = sorted(c["annual_cashflow_yield_pct"] for c in cohorts)
        rets = sorted(c["total_return_pct"] for c in cohorts)
        dds = sorted(c["max_drawdown_pct"] for c in cohorts)
        bh_dds = sorted(c["bh_max_drawdown_pct"] for c in cohorts)
        rolling_stats[key] = {
            "cohorts": len(cohorts),
            "median_1y_cashflow_yield_pct": yields[len(yields) // 2],
            "avg_1y_cashflow_yield_pct": round(sum(yields) / len(yields), 2),
            "pct_cohorts_with_positive_cashflow": round(
                100.0 * sum(1 for y in yields if y > 0) / len(yields), 1
            ),
            "median_1y_return_pct": rets[len(rets) // 2],
            "worst_1y_dd_pct": dds[0],
            "median_1y_dd_pct": dds[len(dds) // 2],
            "bh_worst_1y_dd_pct": bh_dds[0],
        }

    # 4. Core Stock 20% Pool ($14,859 -> TSLA $7,430, SPCX $7,430) 3-tranche DCA vs Lump Sum
    core_results = {}
    for sym in ["TSLA", "SPCX"]:
        bs = data[sym]
        r_dca = simulate_wide_grid(
            sym, bs, 7430.0, [8.0, 16.0, 25.0], 25.0, 45.0, 12.0, skim_ratio_pct=50.0, immediate_first_buy=(sym == "SPCX")
        )
        core_results[sym] = {
            "name": names[sym],
            "latest_price": bs[-1].close,
            "high_52w": round(max(b.high for b in bs[-252:]), 2),
            "low_52w": round(min(b.low for b in bs[-252:]), 2),
            "result": r_dca,
        }

    # 5. Exact First-Wave Order Table based on latest 2026-12-02/03 quotes ($74,296 total capital)
    def make_plan_summary(
        sym: str,
        budget: float,
        drops: list[float],
        anchor: str,
        tp1: float,
        tp2: float,
        trl: float,
    ) -> dict[str, Any]:
        bs = data[sym]
        cur_p = bs[-1].close
        high_52w = round(max(b.high for b in bs[-252:]), 2)
        dd_52w = round(((cur_p - high_52w) / high_52w) * 100.0, 2)
        tranches = compute_tranche_plan(
            budget_usd=budget,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=drops,
            anchor_mode=anchor,
            reference_high=high_52w if anchor == "swing_high" else cur_p,
            current_price=cur_p,
            t1_anchor_price=cur_p if anchor == "deep_dip" else None,
            fee_rate=0.0008,
        )
        t_list = []
        for t in tranches:
            f = compute_order_fees("BUY", t.planned_shares, t.trigger_price, promo_fee_rate_pct=0.08)
            t_list.append({
                "index": t.index,
                "weight_pct": t.weight_pct,
                "drop_pct": t.drop_pct,
                "trigger_price": t.trigger_price,
                "shares": t.planned_shares,
                "gross_usd": f.gross_order_value_usd,
                "fee_usd": f.total_fees_usd,
                "net_out_usd": f.net_settlement_usd,
            })
        t1_shares = tranches[0].planned_shares
        t1_p = tranches[0].trigger_price
        tp_preview = compute_tp_tiers(t1_shares, t1_p, tp1, tp2, trl)
        return {
            "symbol": sym,
            "current_price": cur_p,
            "high_52w": high_52w,
            "drawdown_52w_pct": dd_52w,
            "budget_usd": budget,
            "anchor_mode": anchor,
            "tranches": t_list,
            "tp_after_t1": [
                {"tier": x.tier, "label": x.label, "shares": x.planned_shares, "target_price": x.target_price}
                for x in tp_preview
            ],
        }

    # Wide-Grid Pool = $37,148
    # Option A (Recommended Dual-Track: SMH $18,574 + GRID $18,574)
    # Option B (Balanced Dual-Track: QQQM $18,574 + GRID $18,574)
    # Option C (3-Way Diversified: SMH $12,383 + GRID $12,383 + QQQM $12,382)
    order_tables = {
        "dual_smh_grid": [
            make_plan_summary("SMH", 18574.0, [0.0, 10.0, 20.0], "deep_dip", 18.0, 30.0, 9.0),
            make_plan_summary("GRID", 18574.0, [0.0, 10.0, 18.0], "deep_dip", 15.0, 28.0, 8.0),
        ],
        "dual_qqqm_grid": [
            make_plan_summary("QQQM", 18574.0, [0.0, 8.0, 16.0], "deep_dip", 12.0, 22.0, 7.0),
            make_plan_summary("GRID", 18574.0, [0.0, 10.0, 18.0], "deep_dip", 15.0, 28.0, 8.0),
        ],
        "tri_smh_grid_qqqm": [
            make_plan_summary("SMH", 12383.0, [0.0, 10.0, 20.0], "deep_dip", 18.0, 30.0, 9.0),
            make_plan_summary("GRID", 12383.0, [0.0, 10.0, 18.0], "deep_dip", 15.0, 28.0, 8.0),
            make_plan_summary("QQQM", 12382.0, [0.0, 8.0, 16.0], "deep_dip", 12.0, 22.0, 7.0),
        ],
        "core_stocks": [
            make_plan_summary("TSLA", 7430.0, [0.0, 10.0, 20.0], "deep_dip", 25.0, 45.0, 12.0),
            make_plan_summary("SPCX", 7430.0, [0.0, 12.0, 22.0], "deep_dip", 25.0, 45.0, 12.0),
        ],
    }

    return {
        "generated_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "etf_comparison": etf_comparison,
        "grid_sweep": grid_sweep,
        "rolling_stats": rolling_stats,
        "core_results": core_results,
        "order_tables": order_tables,
    }


if __name__ == "__main__":
    out_path = ROOT / "data" / "backtest_results.json"
    res = run_all()
    out_path.write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
    print(f"SAVED -> {out_path}")

    print("\n=== 6 CANDIDATE ETFs (5Y 2021-12 -> 2026-12 | Standard 6/13/21% & TP 15/28/-8%) ===")
    for row in res["etf_comparison"]:
        s = row["std_5y"]
        sg = row["std_5y_sgov"]
        b = row["bear_2022_2023"]
        print(
            f"{row['symbol']:4s} | Price=${row['latest_price']:6.2f} | 5Y Ret={s['total_return_pct']:+6.1f}% (SGOV4%={sg['total_return_pct']:+6.1f}%) "
            f"| BH={s['bh_return_pct']:+6.1f}% | Cashflow={s['annual_cashflow_yield_pct']:4.1f}%/yr (${s['annual_cashflow_usd']:,.0f}/yr) "
            f"| MaxDD={s['max_drawdown_pct']:6.1f}% (BH {s['bh_max_drawdown_pct']:6.1f}%) "
            f"| Cyc={s['completed_cycles']:2d} Sell={s['sell_fills']:2d} | 22-23BearDD={b['max_drawdown_pct']:6.1f}%"
        )

    print("\n=== BEST PARAMETER COMBOS PER TARGET (BY ANNUAL CASHFLOW & RISK-ADJUSTED RETURN) ===")
    for sym, rows in res["grid_sweep"].items():
        top_cf = sorted(rows, key=lambda r: r["no_idle"]["annual_cashflow_yield_pct"], reverse=True)[:3]
        print(f"\n[{sym}] Top 3 by Cashflow Yield:")
        for r in top_cf:
            x = r["no_idle"]
            xg = r["with_sgov_4pct"]
            print(
                f"  {r['drop_label']} x {r['tp_label']} -> "
                f"Cashflow={x['annual_cashflow_yield_pct']:4.1f}%/yr (${x['annual_cashflow_usd']:,.0f}/yr) | "
                f"5Y Ret={x['total_return_pct']:+6.1f}% (SGOV={xg['total_return_pct']:+6.1f}%) | "
                f"MaxDD={x['max_drawdown_pct']:5.1f}% | Cyc={x['completed_cycles']:2d} | Under={x['max_underwater_days']:3d}d"
            )

    print("\n=== ROLLING 1-YEAR COHORT ROBUSTNESS (~48 MONTHLY START DATES) ===")
    for k, v in res["rolling_stats"].items():
        print(
            f"  {k:32s} | Med 1Y CF={v['median_1y_cashflow_yield_pct']:4.1f}% (Avg {v['avg_1y_cashflow_yield_pct']:4.1f}%) "
            f"| PosCF={v['pct_cohorts_with_positive_cashflow']:5.1f}% | MedRet={v['median_1y_return_pct']:+5.1f}% "
            f"| WorstDD={v['worst_1y_dd_pct']:5.1f}% (BH {v['bh_worst_1y_dd_pct']:5.1f}%)"
        )
