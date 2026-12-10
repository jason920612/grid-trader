"""Taiwan intraday odd-lot (盤中零股) limit pricing from the SEPARATE odd-lot book.

A common-lot price often never fills in the odd-lot auction (odd lots trade at a premium / discount), while a blind
odd-lot price can be fished by a fake order. Rules:
- BUY : raise the engine's common-based limit up to the odd best ask (or last odd print) — never above
        `common_ref * (1 + max_premium_pct)` (no chasing absurd asks).
- SELL: lower the common-based limit down to the odd best bid — but never below `min(intended, common_ref * 0.99)`
        so a fake limit-down odd bid can never take the shares.
Prices are returned unrounded; callers snap to the TW tick and clamp to today's band.
"""

from __future__ import annotations

from typing import Literal, Optional

from ..brokers.base import OddLotQuote

ODD_LOT_MAX_BUY_PREMIUM_PCT = 1.5
ODD_LOT_SELL_FLOOR_RATIO = 0.99
ODD_LOT_MAX_BOOK_AGE_SEC = 180.0


def odd_lot_limit_price(
    action: Literal["BUY", "SELL"],
    intended_limit: float,
    common_ref: float,
    odd: Optional[OddLotQuote],
    *,
    max_premium_pct: float = ODD_LOT_MAX_BUY_PREMIUM_PCT,
    max_book_age_sec: float = ODD_LOT_MAX_BOOK_AGE_SEC,
) -> float:
    if odd is None or common_ref <= 0 or intended_limit <= 0:
        return intended_limit
    book_ok = odd.book_age_sec is not None and odd.book_age_sec <= max_book_age_sec
    trade_ok = odd.trade_age_sec is not None and odd.trade_age_sec <= max_book_age_sec
    if action == "BUY":
        ref = (odd.ask1 if (book_ok and odd.ask1 and odd.ask1 > 0) else None) or (
            odd.last if (trade_ok and odd.last and odd.last > 0) else None
        )
        if ref is None:
            return intended_limit
        cap = max(intended_limit, common_ref * (1.0 + max(max_premium_pct, 0.0) / 100.0))
        return min(max(intended_limit, ref), cap)
    bid = odd.bid1 if (book_ok and odd.bid1 and odd.bid1 > 0) else None
    if bid is None:
        return intended_limit
    floor = min(intended_limit, common_ref * ODD_LOT_SELL_FLOOR_RATIO)
    return max(min(intended_limit, bid), floor)
