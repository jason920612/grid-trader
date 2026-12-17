"""Pure financial and whole-share wide-grid calculations (US & Taiwan TWSE/TPEx markets)."""

from __future__ import annotations

import math
import re
from decimal import Decimal, ROUND_CEILING, ROUND_FLOOR, ROUND_HALF_EVEN, ROUND_HALF_UP, localcontext
from typing import Callable, Literal, Optional

from ..models import AnchorMode, FeeBreakdown, MarketType, TakeProfitTierState, TrancheState

_TW_ETF_RE = re.compile(r"^00\d{2,4}[A-Z]?$")
_TW_BOND_ETF_RE = re.compile(r"^00\d{2,4}B$")
TW_STATUTORY_FEE_RATE = 0.001425  # 0.1425% official TWSE brokerage commission ceiling


def is_tw_etf(symbol: str) -> bool:
    """True for Taiwan ETF tickers (e.g. 0050, 0056, 006208, 00878, 00919, 00679B, 00631L)."""
    clean = (symbol or "").upper().strip()
    return bool(_TW_ETF_RE.match(clean))


def is_tw_bond_etf(symbol: str) -> bool:
    """True for Taiwan bond ETFs (e.g. 00679B, 00687B, 00937B) — 0% securities transaction tax."""
    clean = (symbol or "").upper().strip()
    return bool(_TW_BOND_ETF_RE.match(clean))


def tw_tick_size(price: float, is_etf: bool = False) -> float:
    """Official TWSE/TPEx tick size ladder."""
    p = max(float(price), 0.0)
    if is_etf:
        return 0.01 if p < 50.0 else 0.05
    if p < 10.0:
        return 0.01
    if p < 50.0:
        return 0.05
    if p < 100.0:
        return 0.10
    if p < 500.0:
        return 0.50
    if p < 1000.0:
        return 1.00
    return 5.00


def _tw_tick_decimal(price_dec: Decimal, is_etf: bool) -> Decimal:
    if is_etf:
        return Decimal("0.01") if price_dec < Decimal("50") else Decimal("0.05")
    if price_dec < Decimal("10"):
        return Decimal("0.01")
    if price_dec < Decimal("50"):
        return Decimal("0.05")
    if price_dec < Decimal("100"):
        return Decimal("0.10")
    if price_dec < Decimal("500"):
        return Decimal("0.50")
    if price_dec < Decimal("1000"):
        return Decimal("1.00")
    return Decimal("5.00")


def _snap_tw_decimal(price_dec: Decimal, is_etf: bool, direction: Literal["nearest", "down", "up"]) -> Decimal:
    if price_dec <= Decimal("0.01"):
        return Decimal("0.01")
    tick = _tw_tick_decimal(price_dec, is_etf)
    if direction == "down":
        steps = (price_dec / tick).to_integral_value(rounding=ROUND_FLOOR)
        snapped = steps * tick
    elif direction == "up":
        steps = (price_dec / tick).to_integral_value(rounding=ROUND_CEILING)
        snapped = steps * tick
    else:
        steps = (price_dec / tick).to_integral_value(rounding=ROUND_HALF_UP)
        snapped = steps * tick
    # Re-check if rounding crossed into a coarser tick tier (e.g. 99.98 up -> 100.00 is already valid on 0.50 grid;
    # 49.99 up -> 50.00 valid; guard against any odd case by re-snapping with the new tier's tick).
    new_tick = _tw_tick_decimal(snapped, is_etf)
    if new_tick != tick and snapped > Decimal("0.01"):
        if direction == "down":
            snapped = (snapped / new_tick).to_integral_value(rounding=ROUND_FLOOR) * new_tick
        elif direction == "up":
            snapped = (snapped / new_tick).to_integral_value(rounding=ROUND_CEILING) * new_tick
        else:
            snapped = (snapped / new_tick).to_integral_value(rounding=ROUND_HALF_UP) * new_tick
    return max(snapped, Decimal("0.01"))


def round_tw_price(
    price: float,
    symbol: str = "",
    direction: Literal["nearest", "down", "up"] = "nearest",
    *,
    is_etf: Optional[bool] = None,
    limit_down: Optional[float] = None,
    limit_up: Optional[float] = None,
    clamp_action: Optional[Literal["BUY", "SELL"]] = None,
) -> float:
    """Round a Taiwan stock/ETF price to a strictly valid TWSE/TPEx tick and optionally clamp within ±10% limits.

    - Quantizes float input to 6 decimal places first to prevent IEEE-754 representation drift
      (e.g. `100.0 * 1.10 == 110.00000000000001` snapping up by an extra tick!).
    - When `clamp_action` is specified (P0-1 safety):
      - `BUY`: ONLY clamps DOWN to `limit_up` (NEVER raises a low BUY price up to `limit_down`!).
      - `SELL`: ONLY clamps UP to `limit_down` (NEVER lowers a high SELL price down to `limit_up`!).
    """
    etf_flag = is_tw_etf(symbol) if is_etf is None else bool(is_etf)
    d_price = Decimal(f"{max(float(price), 0.01):.6f}")
    snapped = _snap_tw_decimal(d_price, etf_flag, direction)
    if limit_down is not None and limit_down > 0 and clamp_action != "BUY":
        ld = _snap_tw_decimal(Decimal(f"{float(limit_down):.6f}"), etf_flag, "up")
        if snapped < ld:
            snapped = ld
    if limit_up is not None and limit_up > 0 and clamp_action != "SELL":
        lu = _snap_tw_decimal(Decimal(f"{float(limit_up):.6f}"), etf_flag, "down")
        if snapped > lu:
            snapped = lu
    return float(snapped.quantize(Decimal("0.01")))


TW_MAX_COMMON_SHARES_PER_ORDER = 499_000  # TWSE/TPEx exchange single-order cap: 499 lots (張)


def _split_common_lots_max499(whole_shares: int) -> list[int]:
    """Split a multiple-of-1,000 Common share quantity into chunks of at most 499,000 shares (499 lots)."""
    rem = int(whole_shares)
    out: list[int] = []
    while rem > 0:
        chunk = min(rem, TW_MAX_COMMON_SHARES_PER_ORDER)
        out.append(chunk)
        rem -= chunk
    return out


def is_valid_tw_order_qty(qty: int) -> bool:
    """True if `qty` (in shares / 股) can be placed as a single atomic Taiwan exchange order:
    - 1..999 shares -> IntradayOdd (盤中零股)
    - 1000..499000 (exact multiples of 1,000) -> Common (整股, quantity = qty // 1000, max 499 lots)
    """
    q = int(qty)
    return (1 <= q <= 999) or (1000 <= q <= TW_MAX_COMMON_SHARES_PER_ORDER and q % 1000 == 0)


def snap_tw_order_qty(qty: int) -> int:
    """Snap a planned share quantity down to the largest valid atomic TW order quantity `<= qty`.
    - 1..999 -> unchanged (exact odd-lot shares)
    - >=1000 -> rounded down to nearest multiple of 1,000 (Common lot in shares)
    """
    q = int(qty)
    if q <= 0:
        return 0
    if q <= 999:
        return q
    return (q // 1000) * 1000


def statutory_fee(quantity: int, gross) -> int:
    return max(20 if quantity >= 1000 else 1, int(max(decimal_amount(gross), 0) * 1425 // 1_000_000))


def tw_sale_tax(symbol, gross, stock_tax_pct, etf_tax_pct):
    if is_tw_bond_etf(symbol):
        return 0.0
    rate = etf_tax_pct if is_tw_etf(symbol) else stock_tax_pct
    return float((decimal_amount(gross) * decimal_amount(max(rate, 0))) // 100)


def _calc_single_tw_leg_fee(
    action: Literal["BUY", "SELL"],
    quantity: int,
    unit_price: float,
    order_lot: Literal["Common", "IntradayOdd"],
    symbol: str,
    *,
    discount: float,
    odd_min_fee: float,
    common_min_fee: float,
    stock_tax_pct: float,
    etf_tax_pct: float,
) -> dict:
    """Compute exact Taiwan brokerage commission + securities transaction tax for one atomic leg."""
    gross = cents(allocate(unit_price, quantity))
    min_fee = odd_min_fee if order_lot == "IntradayOdd" else common_min_fee
    raw_comm = gross * TW_STATUTORY_FEE_RATE * discount
    floored_comm = float(math.floor(raw_comm + 1e-9))
    hit_min_fee = bool((discount > 0 or min_fee > 0) and floored_comm < min_fee)
    commission = round(max(floored_comm, min_fee) if (discount > 0 or min_fee > 0) else 0.0, 2)
    tax = tw_sale_tax(symbol, gross, stock_tax_pct, etf_tax_pct) if action == "SELL" else 0.0
    total = round(commission + tax, 2)
    return {
        "quantity": int(quantity),
        "order_lot": order_lot,
        "gross_twd": gross,
        "raw_commission_twd": round(raw_comm, 4),
        "hit_min_fee": hit_min_fee,
        "commission_twd": commission,
        "tax_twd": tax,
        "total_fees_twd": total,
    }


def split_tw_common_odd(qty: int) -> list[tuple[int, Literal["Common", "IntradayOdd"]]]:
    """Wave 2 (A5/B4): the ONE Taiwan split rule — whole lots `(qty // 1000) * 1000` as `Common` (chunked only by the
    exchange's 499-lot single-order cap) + the remainder `qty % 1000` as one `IntradayOdd` order.
    Never moves whole lots onto the thin odd-lot book to save a minimum fee."""
    q = max(int(qty), 0)
    out: list[tuple[int, Literal["Common", "IntradayOdd"]]] = [
        (c_q, "Common") for c_q in _split_common_lots_max499((q // 1000) * 1000)
    ]
    if q % 1000:
        out.append((q % 1000, "IntradayOdd"))
    return out


def optimize_tw_order_legs(
    action: Literal["BUY", "SELL"],
    quantity: int,
    unit_price: float,
    symbol: str = "",
    *,
    tw_fee_discount: float = 0.2,
    tw_odd_lot_min_fee_twd: float = 1.0,
    tw_common_lot_min_fee_twd: float = 20.0,
    tw_stock_tax_rate_pct: float = 0.3,
    tw_etf_tax_rate_pct: float = 0.1,
    order_type: Literal["LMT", "MKT"] = "LMT",
    tif: str = "ROD",
) -> dict:
    """Decompose any Taiwan share quantity into valid atomic TWSE/TPEx orders with ONE predictable rule:
    whole lots as `Common` + the remainder as a single `IntradayOdd` order (at most 2 orders below the 499-lot cap).

    Wave 2 (B4): the old "split whole lots into many odd-lot orders to save the NT$20 minimum fee" optimizer was
    removed on purpose — it moved liquidity-sensitive size onto the thin odd-lot book, multiplied orders and could
    leave a tranche half-filled in a fast market. `saved_fee_twd` is kept (always 0) for API compatibility.
    """
    qty = max(int(quantity), 0)
    price = max(float(unit_price), 0.0)
    discount = max(min(float(tw_fee_discount), 1.0), 0.0)
    odd_min = max(float(tw_odd_lot_min_fee_twd), 0.0)
    common_min = max(float(tw_common_lot_min_fee_twd), 0.0)
    stock_tax = max(float(tw_stock_tax_rate_pct), 0.0)
    etf_tax = max(float(tw_etf_tax_rate_pct), 0.0)
    eff_tif = "ROD" if (tif or "").upper() in ("", "DAY") else (tif or "ROD").upper()

    if qty <= 0 or price <= 0:
        return {
            "legs": [],
            "strategy": "empty",
            "strategy_label_zh": "",
            "saved_fee_twd": 0.0,
            "gross_twd": 0.0,
            "total_commission_twd": 0.0,
            "total_tax_twd": 0.0,
            "total_fees_twd": 0.0,
            "net_settlement_twd": 0.0,
        }

    def _eval_legs(spec: list[tuple[int, Literal["Common", "IntradayOdd"]]]) -> list[dict]:
        return [
            _calc_single_tw_leg_fee(
                action,
                q_leg,
                price,
                lot_kind,
                symbol,
                discount=discount,
                odd_min_fee=odd_min,
                common_min_fee=common_min,
                stock_tax_pct=stock_tax,
                etf_tax_pct=etf_tax,
            )
            for q_leg, lot_kind in spec
            if q_leg > 0
        ]

    # MKT / IOC / FOK are only supported on Common lots (exact multiples of 1,000 shares, <= 499 lots each)
    if order_type == "MKT" or eff_tif in ("IOC", "FOK"):
        if qty < 1000 or qty % 1000 != 0:
            raise ValueError(
                f"台股 {order_type}/{eff_tif} 委託僅支援 1,000 股整數倍（目前 {qty:,} 股）；"
                "含零股的任意股數請改用限價單 LMT + ROD（整股＋零股一次送齊）"
            )
        common_chunks = _split_common_lots_max499(qty)
        chosen = _eval_legs([(c_q, "Common") for c_q in common_chunks])
        strategy = "single_common" if len(common_chunks) == 1 else "multi_common_499_cap"
        saved_fee = 0.0
    else:
        spec = split_tw_common_odd(qty)
        chosen = _eval_legs(spec)
        n_common = sum(1 for _q, lot in spec if lot == "Common")
        has_odd = any(lot == "IntradayOdd" for _q, lot in spec)
        if n_common == 0:
            strategy = "single_odd"
        elif has_odd:
            strategy = "common_plus_odd"
        else:
            strategy = "single_common" if n_common == 1 else "multi_common_499_cap"
        saved_fee = 0.0

    gross_total = round(sum(l["gross_twd"] for l in chosen), 2)
    comm_total = round(sum(l["commission_twd"] for l in chosen), 2)
    tax_total = round(sum(l["tax_twd"] for l in chosen), 2)
    fees_total = round(comm_total + tax_total, 2)
    net_settle = (
        round(gross_total + fees_total, 2)
        if action == "BUY"
        else cents(gross_total, -fees_total)
    )

    parts_zh = [
        f"{l['quantity']:,}股({'盤中零股' if l['order_lot'] == 'IntradayOdd' else '整股'})"
        for l in chosen
    ]
    if strategy == "common_plus_odd":
        label_zh = f"整股＋零股一次送齊（{' + '.join(parts_zh)}）"
    elif strategy == "single_common":
        label_zh = f"單筆整股（{qty:,} 股）"
    elif strategy == "multi_common_499_cap":
        label_zh = f"整股依交易所 499 張單筆上限分送（{' + '.join(parts_zh)}）"
    else:
        label_zh = f"單筆盤中零股（{qty:,} 股，低消 NT${odd_min:g}）"
    _ = common_min

    return {
        "legs": chosen,
        "strategy": strategy,
        "strategy_label_zh": label_zh,
        "saved_fee_twd": saved_fee,
        "gross_twd": gross_total,
        "total_commission_twd": comm_total,
        "total_tax_twd": tax_total,
        "total_fees_twd": fees_total,
        "net_settlement_twd": net_settle,
    }


def compute_tw_order_fees(
    action: Literal["BUY", "SELL"],
    quantity: int,
    unit_price: float,
    symbol: str = "",
    *,
    tw_fee_discount: float = 0.2,
    tw_odd_lot_min_fee_twd: float = 1.0,
    tw_common_lot_min_fee_twd: float = 20.0,
    tw_stock_tax_rate_pct: float = 0.3,
    tw_etf_tax_rate_pct: float = 0.1,
    order_type: Literal["LMT", "MKT"] = "LMT",
    tif: str = "ROD",
    actual_order_lot: Optional[Literal["Common", "IntradayOdd"]] = None,
) -> FeeBreakdown:
    """Compute Taiwan stock/ETF brokerage commission + SELL tax.
    - When `actual_order_lot` is provided (placed/filled atomic order, P1-4), bills strictly against
      the actual exchange lot type (`Common` NT$20 min vs `IntradayOdd` NT$1 min) with zero optimizer assumptions!
    - Otherwise (planning/preview), uses `optimize_tw_order_legs` respecting `order_type` & `tif`.
    """
    qty = max(int(quantity), 0)
    price = max(float(unit_price), 0.0)
    discount = max(min(float(tw_fee_discount), 1.0), 0.0)

    if qty <= 0 or price <= 0:
        return FeeBreakdown(
            action=action,
            quantity=qty,
            unit_price=round(price, 2),
            gross_order_value_usd=0.0,
            applied_fee_rate_pct=round(TW_STATUTORY_FEE_RATE * discount * 100.0, 4),
            is_overflow_rate=False,
            monthly_used_before_usd=0.0,
            monthly_used_after_usd=0.0,
            monthly_cap_usd=0.0,
            commission_usd=0.0,
            taf_fee_usd=0.0,
            sec_fee_usd=0.0,
            tax_usd=0.0,
            currency="TWD",
            total_fees_usd=0.0,
            net_settlement_usd=0.0,
            cash_delta_usd=0.0,
            warning=None,
        )

    if actual_order_lot in ("Common", "IntradayOdd"):
        leg = _calc_single_tw_leg_fee(
            action=action,
            quantity=qty,
            unit_price=price,
            order_lot=actual_order_lot,
            symbol=symbol,
            discount=discount,
            odd_min_fee=max(float(tw_odd_lot_min_fee_twd), 0.0),
            common_min_fee=max(float(tw_common_lot_min_fee_twd), 0.0),
            stock_tax_pct=max(float(tw_stock_tax_rate_pct), 0.0),
            etf_tax_pct=max(float(tw_etf_tax_rate_pct), 0.0),
        )
        lot_zh = "盤中零股" if actual_order_lot == "IntradayOdd" else "整股"
        plan = {
            "legs": [leg],
            "strategy": "single_odd" if actual_order_lot == "IntradayOdd" else "single_common",
            "strategy_label_zh": f"{qty:,}股({lot_zh})",
            "saved_fee_twd": 0.0,
            "gross_twd": leg["gross_twd"],
            "total_commission_twd": leg["commission_twd"],
            "total_tax_twd": leg["tax_twd"],
            "total_fees_twd": leg["total_fees_twd"],
            "net_settlement_twd": (
                round(leg["gross_twd"] + leg["total_fees_twd"], 2)
                if action == "BUY"
                else cents(leg["gross_twd"], -leg["total_fees_twd"])
            ),
        }
    else:
        # Gracefully fall back to LMT/ROD sizing for fee estimation if caller passes odd qty with MKT preview
        eff_otype = order_type
        eff_tif = tif
        if (eff_otype == "MKT" or (eff_tif or "").upper() in ("IOC", "FOK")) and (qty < 1000 or qty % 1000 != 0):
            eff_otype = "LMT"
            eff_tif = "ROD"

        plan = optimize_tw_order_legs(
            action=action,
            quantity=qty,
            unit_price=price,
            symbol=symbol,
            tw_fee_discount=discount,
            tw_odd_lot_min_fee_twd=tw_odd_lot_min_fee_twd,
            tw_common_lot_min_fee_twd=tw_common_lot_min_fee_twd,
            tw_stock_tax_rate_pct=tw_stock_tax_rate_pct,
            tw_etf_tax_rate_pct=tw_etf_tax_rate_pct,
            order_type=eff_otype,
            tif=eff_tif,
        )
    gross = plan["gross_twd"]
    commission = plan["total_commission_twd"]
    tax = plan["total_tax_twd"]
    total_fees = plan["total_fees_twd"]
    net_settlement = plan["net_settlement_twd"]
    effective_rate_pct = round((commission / gross) * 100.0, 4) if gross > 0 else 0.0
    cash_delta = -net_settlement if action == "BUY" else net_settlement

    fees = FeeBreakdown(
        action=action,
        quantity=qty,
        unit_price=round(price, 2),
        gross_order_value_usd=gross,
        applied_fee_rate_pct=effective_rate_pct,
        is_overflow_rate=False,
        monthly_used_before_usd=0.0,
        monthly_used_after_usd=0.0,
        monthly_cap_usd=0.0,
        commission_usd=commission,
        taf_fee_usd=0.0,
        sec_fee_usd=0.0,
        tax_usd=tax,
        currency="TWD",
        tw_lot_strategy=plan["strategy"],
        tw_lot_summary_zh=plan["strategy_label_zh"],
        tw_saved_fee_twd=plan["saved_fee_twd"],
        tw_legs=[
            {
                "quantity": l["quantity"],
                "order_lot": l["order_lot"],
                "commission_twd": l["commission_twd"],
                "tax_twd": l["tax_twd"],
                "total_fees_twd": l["total_fees_twd"],
            }
            for l in plan["legs"]
        ],
        total_fees_usd=total_fees,
        net_settlement_usd=net_settlement,
        cash_delta_usd=cash_delta,
        warning=None,
    )
    if action == "BUY":
        fees._tw_buy_reserve = cents(*(
            cents(leg["gross_twd"], max(leg["total_fees_twd"], statutory_fee(leg["quantity"], leg["gross_twd"])))
            for leg in plan["legs"]
        ))
    return fees


def _us_fee_parts(action, qty, promo, overflow, promo_rate, overflow_rate, minimum, taf, taf_max, sec):
    """Apply floors and rounding once, after accumulating the order's tier slices."""
    raw = (promo * decimal_amount(promo_rate) + overflow * decimal_amount(overflow_rate)) / 100
    commission = cents(max(raw, Decimal(".01"), decimal_amount(minimum) if overflow else 0))
    if action != "SELL":
        return commission, 0.0, 0.0
    taf_due = (qty * decimal_amount(taf)).quantize(Decimal(".01"), rounding=ROUND_CEILING)
    return commission, cents(min(taf_due, decimal_amount(taf_max))), cents((promo + overflow) * decimal_amount(sec) / 10**6)


def raw_sequence(seq):
    return None if seq in (None, "") else str(seq)


def possible_legacy_sequence(seq):
    """Old length-prefixed sort keys can collide with genuine zero-padded broker IDs."""
    s = raw_sequence(seq)
    if not s:
        return False
    if re.fullmatch(r"(?:[01nN]:)?[0-9]{1,20}[:|][0-9]+(?::[0-9]+)?", s):
        return True
    if s.startswith("000") and s.isascii() and s.isdigit():
        return any((s[:width].lstrip("0") == str(len(s) - width)) for width in range(4, min(21, len(s))))
    return False


def seq_sort_key(seq):
    """Compare broker identifiers without integer conversion or changing the stored text."""
    s = raw_sequence(seq)
    if s is None:
        return (0, 0, "", "")
    if s.isascii() and s.isdigit():
        digits = s.lstrip("0") or "0"
        return (1, len(digits), digits, s)
    return (2, 0, s, s)


def execution_key(created_at, seq, order_id, fallback_idx):
    return created_at, seq_sort_key(seq), order_id if seq not in (None, "") else "", fallback_idx


def fill_sort_key(row, fallback_idx=0):
    seq = row["deal_seq"] if "deal_seq" in row.keys() else None
    return execution_key(row["created_at"], seq, row["order_id"], fallback_idx)


def _alloc_sort_key(pair):
    idx, row = pair
    return fill_sort_key(row, idx)


def us_fee_allocations(rows, settings, revised=None, *, versions=None):
    """Allocate monthly quota in execution order, including volume from imported orders."""
    ordered = [r for _, r in sorted(enumerate(rows), key=_alloc_sort_key)]
    usage = {}
    for row in ordered:
        rates = versions.get(row["id"], settings) if versions else settings
        cap = decimal_amount(rates.monthly_fee_cap_usd)
        month = row["created_at"][:7]
        gross = decimal_amount((revised or {}).get(row["id"], row["notional_usd"]))
        used = usage.get(month, Decimal(0))
        usage[month] = used + gross
        yield row, gross, min(gross, max(cap - used, 0))


def us_total_fee(action, qty, promo, overflow, settings):
    return cents(*_us_fee_parts(
        action, qty, promo, overflow, settings.fee_rate_pct, settings.overflow_fee_rate_pct,
        settings.overflow_min_fee_usd, settings.taf_fee_per_share_usd, settings.taf_max_fee_usd,
        settings.sec_fee_rate_per_million,
    ))


def us_flat_minimum(action, settings):
    return (not (settings.fee_rate_pct or settings.overflow_fee_rate_pct or settings.overflow_min_fee_usd)
            and (action == "BUY" or not (settings.taf_fee_per_share_usd or settings.sec_fee_rate_per_million)))


def incremental_fee(quote_total, booked):
    """A lower cumulative quote cannot refund an earlier execution."""
    return max(0.0, cents(quote_total, -booked))


def us_fee_timeline(rows, settings, revised=None, *, versions=None):
    """Return each order's cumulative fee and the marginal fee for each execution in ledger order."""
    totals, fees, notionals = {}, {}, {}
    for row, gross, eligible in us_fee_allocations(rows, settings, revised, versions=versions):
        oid, fid = row["order_id"], row["id"]
        if fid is None:  # legacy volume, no attributable execution to reprice
            continue
        qty, promo, overflow = totals.get(oid, (0, Decimal(0), Decimal(0)))
        qty += row["delta_qty"]
        promo += eligible
        overflow += gross - eligible
        totals[oid] = qty, promo, overflow
        rates = versions.get(fid, settings) if versions else settings
        total = us_total_fee(row["action"], qty, promo, overflow, rates)
        previous, slices = fees.get(oid, (0, {}))
        slices[fid] = incremental_fee(total, previous)
        fees[oid] = cents(previous, slices[fid]), slices
        if us_flat_minimum(row["action"], rates):
            notionals.setdefault(oid, {})[fid] = gross
        else:
            notionals.pop(oid, None)
    for oid, chunks in notionals.items():
        total, slices = fees[oid]
        gross = sum(chunks.values())
        if len(chunks) == len(slices) > 1 and total > 0 and gross > 0:
            # Round each share once. The first largest execution gets the rounding difference.
            for fid, part in chunks.items():
                slices[fid] = float(allocate(total, part, gross))
            best = max(chunks, key=chunks.get)
            slices[best] = cents(slices[best], total, -cents(*slices.values()))
    return fees


def compute_order_fees(
    action: Literal["BUY", "SELL"],
    quantity: int,
    unit_price: float,
    monthly_used_before_usd: float = 0.0,
    monthly_cap_usd: float = 50000.0,
    promo_fee_rate_pct: float = 0.08,
    overflow_fee_rate_pct: float = 1.0,
    overflow_min_fee_usd: float = 0.0,
    taf_per_share_usd: float = 0.000166,
    taf_max_usd: float = 8.30,
    sec_rate_per_million: float = 0.0,
) -> FeeBreakdown:
    """Compute complete US sub-brokerage fees (SinoPac 0.08% + >$50k overflow + FINRA TAF + SEC)
    and exact net USD cash outflow (BUY) or inflow (SELL)."""
    qty = max(int(quantity), 0)
    price = max(float(unit_price), 0.0)
    gross = cents(allocate(price, qty))
    used_before = max(float(monthly_used_before_usd), 0.0)
    cap = max(float(monthly_cap_usd), 0.0)
    used_after = round(used_before + gross, 2)

    if gross <= 0 or qty <= 0:
        return FeeBreakdown(
            action=action,
            quantity=qty,
            unit_price=round(price, 2),
            gross_order_value_usd=0.0,
            applied_fee_rate_pct=promo_fee_rate_pct,
            is_overflow_rate=False,
            monthly_used_before_usd=round(used_before, 2),
            monthly_used_after_usd=round(used_before, 2),
            monthly_cap_usd=round(cap, 2),
            commission_usd=0.0,
            taf_fee_usd=0.0,
            sec_fee_usd=0.0,
            total_fees_usd=0.0,
            net_settlement_usd=0.0,
            cash_delta_usd=0.0,
            warning=None,
        )

    # Split notional between promo quota (<= $50,000) and overflow portion (> $50,000)
    promo_notional = min(allocate(gross), max(allocate(cap) - allocate(used_before), 0))
    overflow_notional = allocate(gross) - promo_notional
    is_overflow = overflow_notional > 0
    commission, taf_fee, sec_fee = _us_fee_parts(
        action, qty, promo_notional, overflow_notional, promo_fee_rate_pct, overflow_fee_rate_pct,
        overflow_min_fee_usd, taf_per_share_usd, taf_max_usd, sec_rate_per_million,
    )
    effective_rate_pct = round((commission / gross) * 100.0, 4)
    total_fees = cents(commission, taf_fee, sec_fee)
    if action == "BUY":
        net_settlement = round(gross + total_fees, 2)
        cash_delta = -net_settlement
    else:
        net_settlement = cents(gross, -total_fees)
        cash_delta = net_settlement

    warning: Optional[str] = None
    if is_overflow:
        warning = (
            f"此筆將使本月累計交易額達 ${used_after:,.0f}，超出 {promo_fee_rate_pct:g}% 優惠費率月額度上限 ${cap:,.0f}！"
            f"超出額度 ${overflow_notional:,.0f} 已改以牌告上限 {overflow_fee_rate_pct:g}% 試算（實際依券商約定費率為準）。"
        )
    elif cap > 0 and used_after >= cap * 0.8:
        pct = round((used_after / cap) * 100.0, 1)
        warning = f"成交後本月交易額將達優惠上限 {pct}%（${used_after:,.0f} / ${cap:,.0f}）。"

    return FeeBreakdown(
        action=action,
        quantity=qty,
        unit_price=round(price, 2),
        gross_order_value_usd=gross,
        applied_fee_rate_pct=effective_rate_pct,
        is_overflow_rate=is_overflow,
        monthly_used_before_usd=round(used_before, 2),
        monthly_used_after_usd=used_after,
        monthly_cap_usd=round(cap, 2),
        commission_usd=commission,
        taf_fee_usd=taf_fee,
        sec_fee_usd=sec_fee,
        total_fees_usd=total_fees,
        net_settlement_usd=net_settlement,
        cash_delta_usd=cash_delta,
        warning=warning,
    )


def normalize_weights(weights: list[float]) -> list[float]:
    total = sum(weights)
    if total <= 0:
        return [100.0 / len(weights)] * len(weights)
    return [round(w * 100.0 / total, 4) for w in weights]


def compute_tranche_plan(
    budget_usd: float,
    tranche_weights: list[float],
    buy_drops_pct: list[float],
    anchor_mode: AnchorMode,
    reference_high: float,
    current_price: float,
    t1_anchor_price: Optional[float] = None,
    fee_rate: float = 0.0008,
    market: MarketType = "US",
    symbol: str = "",
) -> list[TrancheState]:
    """Compute whole-share inverted-pyramid buy tranches.

    - In ``deep_dip`` mode:
      Tranche 1 targets ``current_price * (1 - drop_1/100)`` (or current_price when drop_1 == 0).
      Tranche 2 & 3 step downward relative to Tranche 1 anchor price (fill price once filled,
      otherwise planned T1 trigger price), preventing deeply discounted ETFs (like SMH -33%)
      from firing all 3 tranches simultaneously on day 1.
    - In ``swing_high`` mode:
      All tranches calculate trigger prices directly as ``reference_high * (1 - drop_i/100)``.
    - For ``market == "TW"``: rounds trigger prices to valid TWSE/TPEx ticks and snaps planned shares
      to atomic exchange quantities (1–999 odd-lot shares or exact multiples of 1,000 common shares).
    """
    norm_weights = normalize_weights(tranche_weights)
    n = min(len(norm_weights), len(buy_drops_pct))
    tranches: list[TrancheState] = []

    def _round_px(px: float) -> float:
        if market == "TW":
            return round_tw_price(px, symbol, "down")
        return round(px, 2)

    base_high = max(reference_high, current_price, 0.01)
    raw_t1_price = (
        t1_anchor_price
        if (t1_anchor_price and t1_anchor_price > 0)
        else (
            current_price * (1.0 - buy_drops_pct[0] / 100.0)
            if anchor_mode == "deep_dip"
            else base_high * (1.0 - buy_drops_pct[0] / 100.0)
        )
    )
    planned_t1_price = _round_px(raw_t1_price)

    for idx in range(n):
        weight = norm_weights[idx]
        drop = float(buy_drops_pct[idx])
        allocated = round(budget_usd * (weight / 100.0), 2)

        if anchor_mode == "deep_dip":
            if idx == 0:
                trigger_price = planned_t1_price
            else:
                trigger_price = _round_px(planned_t1_price * (1.0 - drop / 100.0))
        else:
            trigger_price = _round_px(base_high * (1.0 - drop / 100.0))

        trigger_price = max(trigger_price, 0.01)
        # Account for fee so notional + fee stays within allocated budget;
        # Taiwan tranches keep full integer shares and execute via minimum-cost Common/Odd leg decomposition!
        planned_shares = int(math.floor(allocated / (trigger_price * (1.0 + fee_rate))))
        tranches.append(
            TrancheState(
                index=idx + 1,
                weight_pct=round(weight, 2),
                drop_pct=drop,
                trigger_price=trigger_price,
                allocated_usd=allocated,
                planned_shares=max(planned_shares, 0),
            )
        )

    return tranches


def tranche_plan_untradable_reason(tranches: list[TrancheState], anchor_mode: AnchorMode) -> str:
    """Return why a plan can never buy anything ('' when fine).

    Zero-share tranches are skipped, and `deep_dip` T2+ wait for a T1 fill, so a 0-share T1 leaves the
    bot "monitoring" forever without ever placing an order.
    """
    if not any(t.planned_shares > 0 for t in tranches):
        return "預算不足以買進任何一批（每批皆不足 1 股），請提高總投入額度"
    if anchor_mode == "deep_dip" and tranches[0].planned_shares <= 0:
        return (
            f"第 1 批資金 {tranches[0].allocated_usd:,.0f} 不足 1 股（觸發價 {tranches[0].trigger_price:,.2f}），"
            "深跌階梯須先成交第 1 批才會啟動後續批次，此機器人將永遠不會下單；請提高總投入額度或第 1 批權重"
        )
    return ""


def split_whole_shares_three_tiers(total_shares: int) -> tuple[int, int, int]:
    """Split integer shares into 3 take-profit tiers cleanly (sum == total_shares).

    Rules:
    - 0 shares -> (0, 0, 0)
    - 1 share  -> (0, 0, 1)  (hold single share for trailing stop)
    - 2 shares -> (1, 0, 1)  (lock 1 at TP1, trail 1)
    - >= 3     -> floor(N/3), floor(N/3), remainder (gives trailing tier the extra share)
    """
    if total_shares <= 0:
        return (0, 0, 0)
    if total_shares == 1:
        return (0, 0, 1)
    if total_shares == 2:
        return (1, 0, 1)
    t1 = total_shares // 3
    t2 = total_shares // 3
    t3 = total_shares - t1 - t2
    return (t1, t2, t3)


def compute_tp_tiers(
    total_shares: int,
    avg_cost: float,
    tp1_pct: float,
    tp2_pct: float,
    trailing_stop_pct: float,
    trailing_high_price: float = 0.0,
    trailing_armed: bool = False,
    existing_tiers: Optional[list[TakeProfitTierState]] = None,
    market: MarketType = "US",
    symbol: str = "",
) -> list[TakeProfitTierState]:
    """Build or refresh 3-tier take-profit schedule preserving filled states with zero zombie shares.

    Invariant: Sum of remaining unfilled shares across all non-filled tiers ALWAYS equals `total_shares`.
    """
    prev_map = {t.tier: t for t in (existing_tiers or [])}
    old1 = prev_map.get(1)
    old2 = prev_map.get(2)
    old3 = prev_map.get(3)

    prev_t1_filled = bool(old1 and old1.status == "filled")
    prev_t2_filled = bool(old2 and old2.status == "filled")
    prev_t3_filled = bool(old3 and old3.status == "filled")

    f1 = old1.filled_shares if old1 else 0
    f2 = old2.filled_shares if old2 else 0
    f3 = old3.filled_shares if old3 else 0

    # Compute planned_shares (= filled_shares + remaining_to_sell) so sum(remaining) == total_shares
    if total_shares <= 0:
        q1, q2, q3 = f1, f2, f3
    elif prev_t1_filled and prev_t2_filled:
        q1 = f1
        q2 = f2
        q3 = f3 + total_shares
    elif prev_t1_filled:
        q1 = f1
        t2_in_progress = bool(
            old2
            and (
                old2.status in ("staged", "submitted", "cancel_pending", "unknown")
                or (0 < f2 < old2.planned_shares)
            )
        )
        if t2_in_progress and old2 is not None:
            rem2 = min(max(old2.planned_shares - f2, 0), total_shares)
        else:
            rem2 = total_shares // 2
        rem3 = total_shares - rem2
        q2 = f2 + rem2
        q3 = f3 + rem3
    else:
        t1_in_progress = bool(
            old1
            and (
                old1.status in ("staged", "submitted", "cancel_pending", "unknown")
                or (0 < f1 < old1.planned_shares)
            )
        )
        if t1_in_progress and old1 is not None:
            rem1 = min(max(old1.planned_shares - f1, 0), total_shares)
            left = total_shares - rem1
            rem2 = left // 2
            rem3 = left - rem2
        else:
            rem1, rem2, rem3 = split_whole_shares_three_tiers(total_shares)
        q1 = f1 + rem1
        q2 = f2 + rem2
        q3 = f3 + rem3

    def _round_tp_px(px: float, direction: Literal["nearest", "down", "up"] = "up") -> float:
        if market == "TW":
            return round_tw_price(px, symbol, direction)
        return round(px, 2)

    tp1_price = _round_tp_px(avg_cost * (1.0 + tp1_pct / 100.0), "up") if avg_cost > 0 else None
    tp2_price = _round_tp_px(avg_cost * (1.0 + tp2_pct / 100.0), "up") if avg_cost > 0 else None
    trail_trigger = (
        _round_tp_px(trailing_high_price * (1.0 - trailing_stop_pct / 100.0), "down")
        if trailing_high_price > 0
        else None
    )

    tiers: list[TakeProfitTierState] = []
    _active_lock_statuses = ("staged", "submitted", "cancel_pending", "unknown")

    # Tier 1
    tiers.append(
        TakeProfitTierState(
            tier=1,
            label=f"第 1 階停利 (+{tp1_pct:g}%)",
            target_profit_pct=tp1_pct,
            sell_ratio_pct=33.3,
            planned_shares=q1,
            target_price=tp1_price,
            filled_shares=f1,
            fill_price=old1.fill_price if old1 else None,
            filled_at=old1.filled_at if old1 else None,
            staged_order_id=old1.staged_order_id if (old1 and old1.status in _active_lock_statuses) else None,
            staged_at=old1.staged_at if (old1 and old1.status in _active_lock_statuses) else None,
            user_hold_date=old1.user_hold_date if old1 else None,
            status=(
                old1.status
                if (old1 and old1.status in ("filled", *_active_lock_statuses))
                else "waiting"
            ),
        )
    )

    # Tier 2
    tiers.append(
        TakeProfitTierState(
            tier=2,
            label=f"第 2 階停利 (+{tp2_pct:g}%)",
            target_profit_pct=tp2_pct,
            sell_ratio_pct=33.3,
            planned_shares=q2,
            target_price=tp2_price,
            filled_shares=f2,
            fill_price=old2.fill_price if old2 else None,
            filled_at=old2.filled_at if old2 else None,
            staged_order_id=old2.staged_order_id if (old2 and old2.status in _active_lock_statuses) else None,
            staged_at=old2.staged_at if (old2 and old2.status in _active_lock_statuses) else None,
            user_hold_date=old2.user_hold_date if old2 else None,
            status=(
                old2.status
                if (old2 and old2.status in ("filled", *_active_lock_statuses))
                else "waiting"
            ),
        )
    )

    # Tier 3 (Trailing Stop) — Wave 2 (A2): a single `exiting` state while the protective exit is in progress
    t3_rem = max(q3 - f3, 0)
    t3_status = "waiting"
    t3_exit_active = bool(old3 and old3.exit_active and t3_rem > 0 and total_shares > 0)
    if old3 and old3.status in _active_lock_statuses:
        t3_status = old3.status
    elif t3_exit_active:
        t3_status = "exiting"
    elif old3 and old3.status == "filled":
        # P1-11: If bot STILL holds unsold shares (e.g., concurrent manual sell was cancelled),
        # Tier 3 MUST re-arm rather than staying `filled` and leaving shares unprotected!
        if t3_rem > 0 and total_shares > 0:
            t3_status = "armed" if trailing_armed else "waiting"
        else:
            t3_status = "filled"
    elif trailing_armed and t3_rem > 0:
        t3_status = "armed"

    tiers.append(
        TakeProfitTierState(
            tier=3,
            label=f"第 3 階移動停利 (高點回跌 -{trailing_stop_pct:g}%)",
            trailing_drop_pct=trailing_stop_pct,
            sell_ratio_pct=33.4,
            planned_shares=q3,
            target_price=trail_trigger,
            filled_shares=f3,
            fill_price=old3.fill_price if old3 else None,
            filled_at=old3.filled_at if old3 else None,
            staged_order_id=(
                old3.staged_order_id if (old3 and (old3.status in _active_lock_statuses or t3_exit_active)) else None
            ),
            staged_at=old3.staged_at if (old3 and (old3.status in _active_lock_statuses or t3_exit_active)) else None,
            user_hold_date=old3.user_hold_date if old3 else None,
            reprice_attempts=old3.reprice_attempts if old3 else 0,
            reprice_anchor_price=old3.reprice_anchor_price if old3 else None,
            pending_reprice=old3.pending_reprice if old3 else False,
            reprice_et_date=old3.reprice_et_date if old3 else None,
            reprice_cooldown_until=old3.reprice_cooldown_until if old3 else None,
            exit_active=t3_exit_active,
            status=t3_status,
        )
    )
    return tiers


def decimal_amount(value) -> Decimal:
    return Decimal(str(value))


def allocate(value, numerator=1, denominator=1, places=2) -> Decimal:
    """Round a single exact product/division, including signed half-cent ties."""
    if denominator <= 0:
        raise ValueError("分攤股數必須大於零")
    with localcontext() as ctx:
        ctx.prec = 64
        result = decimal_amount(value) * decimal_amount(numerator) / decimal_amount(denominator)
        return result.quantize(Decimal(1).scaleb(-places), rounding=ROUND_HALF_EVEN)


def ledger_number(value, numerator=1, denominator=1, places=4):
    """Adapt an already quantized amount to the numeric fields used by SQLite and Pydantic."""
    return float(allocate(value, numerator, denominator, places))


def cents(*values):
    return ledger_number(sum(map(decimal_amount, values), Decimal(0)), places=2)


def held_gross(owner, shares: int) -> Decimal:
    if owner is None or shares <= 0:
        return Decimal(0)
    if owner.pure_cost is not None:
        return decimal_amount(owner.pure_cost)
    basis = decimal_amount(owner.total_cost_basis)
    avg = decimal_amount(owner.avg_cost)
    if hasattr(owner, "fees_paid_usd"):
        gross = basis - decimal_amount(owner.fees_paid_usd)
        if gross > 0 and allocate(gross, 1, shares) == avg:
            return allocate(gross)
    legacy = allocate(avg, shares)
    return basis if 0 < basis < legacy and legacy - basis <= Decimal("0.005") * shares else legacy


def gross_after_sale(owner, shares: int, sold: int):
    if sold >= shares:
        return 0
    gross = held_gross(owner, shares)
    return cents(gross, -allocate(gross, sold, shares))


def cumulative_skim(order, bot, pools, realized):
    cumulative = allocate(decimal_amount(order.booked_realized_profit_usd) + decimal_amount(realized))
    booked = decimal_amount(order.booked_skimmed_profit_usd)
    desired = allocate(max(cumulative, 0), bot.skim_ratio_pct, 100) - booked
    available = max(0, min(booked, decimal_amount(bot.skimmed_profit_usd), decimal_amount(pools.skimmed_cash_pool_usd)))
    return cents(cumulative), cents(max(desired, -available))


def compute_profit_skim(
    shares_sold: int,
    avg_cost: float,
    sell_price: float,
    skim_ratio_pct: float,
    fee_rate: float = 0.0008,
    total_fee_override: Optional[float] = None,
    gross_proceeds_override: Optional[float] = None,
    cost_basis_override: Optional[float] = None,
) -> dict[str, float]:
    """Compute proceeds, fee, realized profit, returned principal, and skimmed cash."""
    gross = allocate(gross_proceeds_override) if gross_proceeds_override is not None else allocate(sell_price, shares_sold)
    fee = allocate(total_fee_override) if total_fee_override is not None else allocate(gross, fee_rate)
    net_proceeds = gross - fee
    cost_basis = allocate(cost_basis_override) if cost_basis_override is not None else allocate(avg_cost, shares_sold)
    realized_profit = net_proceeds - cost_basis
    skimmed = allocate(max(realized_profit, 0), skim_ratio_pct, 100)
    principal_returned = min(net_proceeds, cost_basis)
    compounded = net_proceeds - principal_returned - skimmed

    return {
        "gross_proceeds_usd": cents(gross),
        "fee_usd": cents(fee),
        "net_proceeds_usd": cents(net_proceeds),
        "cost_basis_usd": cents(cost_basis),
        "realized_profit_usd": cents(realized_profit),
        "principal_returned_usd": cents(principal_returned),
        "profit_skimmed_usd": cents(skimmed),
        "profit_compounded_usd": cents(compounded),
    }


def estimate_preview(
    budget_usd: float,
    tranche_weights: list[float],
    buy_drops_pct: list[float],
    anchor_mode: AnchorMode,
    reference_high: float,
    current_price: float,
    tp1_pct: float,
    tp2_pct: float,
    trailing_stop_pct: float,
    fee_rate: float = 0.0008,
    market: MarketType = "US",
    symbol: str = "",
) -> dict:
    """Preview whole-share plan, fee estimate, and projected blended avg cost."""
    tranches = compute_tranche_plan(
        budget_usd=budget_usd,
        tranche_weights=tranche_weights,
        buy_drops_pct=buy_drops_pct,
        anchor_mode=anchor_mode,
        reference_high=reference_high,
        current_price=current_price,
        fee_rate=fee_rate,
        market=market,
        symbol=symbol,
    )

    total_planned_shares = sum(t.planned_shares for t in tranches)
    total_deployed = round(sum(t.planned_shares * t.trigger_price for t in tranches), 2)
    total_est_fees = round(total_deployed * fee_rate, 2)
    leftover_cash = round(max(budget_usd - total_deployed - total_est_fees, 0.0), 2)
    blended_avg = round(total_deployed / total_planned_shares, 2) if total_planned_shares > 0 else 0.0

    # Also preview take-profit tiers assuming Tranche 1 filled (most common initial view)
    t1_shares = tranches[0].planned_shares if tranches else 0
    t1_price = tranches[0].trigger_price if tranches else current_price
    tp_after_t1 = compute_tp_tiers(
        total_shares=t1_shares,
        avg_cost=t1_price,
        tp1_pct=tp1_pct,
        tp2_pct=tp2_pct,
        trailing_stop_pct=trailing_stop_pct,
        market=market,
        symbol=symbol,
    )
    tp_all_filled = compute_tp_tiers(
        total_shares=total_planned_shares,
        avg_cost=blended_avg,
        tp1_pct=tp1_pct,
        tp2_pct=tp2_pct,
        trailing_stop_pct=trailing_stop_pct,
        market=market,
        symbol=symbol,
    )

    # Bots trade without further confirmation, so spell out which tranches are ALREADY at/below their trigger
    # and would be bought right away. `deep_dip` T2+ re-anchor to the T1 fill, so only T1 can be immediate there.
    candidates = tranches[:1] if anchor_mode == "deep_dip" else tranches
    immediate = [t for t in candidates if t.planned_shares > 0 and current_price <= t.trigger_price]
    immediate_gross = sum(t.planned_shares for t in immediate) * current_price

    return {
        "immediate_tranches": [t.index for t in immediate],
        "immediate_cost_usd": round(immediate_gross * (1.0 + fee_rate), 2),
        "untradable_reason": tranche_plan_untradable_reason(tranches, anchor_mode),
        "current_price": round(current_price, 2),
        "reference_high": round(max(reference_high, current_price), 2),
        "tranches": [t.model_dump() for t in tranches],
        "total_planned_shares": total_planned_shares,
        "total_deployed_usd": total_deployed,
        "total_estimated_fee_usd": total_est_fees,
        "leftover_cash_usd": leftover_cash,
        "blended_avg_cost_all_filled": blended_avg,
        "tp_preview_after_t1": [t.model_dump() for t in tp_after_t1],
        "tp_preview_all_filled": [t.model_dump() for t in tp_all_filled],
    }
