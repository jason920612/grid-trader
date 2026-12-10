"""Broker rejection classifier.

Only `other` (an unexplained rejection) counts toward reject backoff / automatic cooldown. Every other category has
a known, external cause (market closed, price band, cash, CA, rate limit, maintenance...) where escalating backoff or
pausing the bot would only hurt — and NO category may ever block protective exits (TP1/TP2/Tier 3/manual sell-all).
"""

from __future__ import annotations

from typing import Literal

RejectCategory = Literal[
    "market_closed",
    "out_of_price_band",
    "insufficient_sellable_qty",
    "cash_or_quota_limit",
    "disposition_prepay_required",
    "ca_expired",
    "rate_limited",
    "system_maintenance",
    "other",
]

REJECT_CATEGORY_LABEL_ZH: dict[str, str] = {
    "market_closed": "非交易時段／市場未開放",
    "out_of_price_band": "超出漲跌停價格範圍",
    "insufficient_sellable_qty": "可賣庫存不足",
    "cash_or_quota_limit": "資金或額度不足",
    "disposition_prepay_required": "處置股需預收款券",
    "ca_expired": "CA 憑證過期",
    "rate_limited": "券商流量／頻率限制",
    "system_maintenance": "券商系統維護中",
    "other": "其他券商拒單",
}

# US has no daily 漲跌停 band and no 處置股: the same categories read in US terms on US accounts
REJECT_CATEGORY_LABEL_ZH_US: dict[str, str] = {
    **REJECT_CATEGORY_LABEL_ZH,
    "out_of_price_band": "超出交易所允許委託價格範圍",
    "disposition_prepay_required": "預收款券或可用額度不足",
}


def reject_label_zh(category: str, market: str = "TW") -> str:
    labels = REJECT_CATEGORY_LABEL_ZH if market == "TW" else REJECT_CATEGORY_LABEL_ZH_US
    return labels.get(category, category)

# error_code (BrokerOrderResult.error_code) -> category
_CODE_MAP: dict[str, RejectCategory] = {
    "system_maintenance": "system_maintenance",
    "ca_expired": "ca_expired",
    "rate_limited": "rate_limited",
    "closing_auction_restricted": "market_closed",
    "market_closed": "market_closed",
}

# Ordered: first match wins (most specific causes first).
_KEYWORDS: list[tuple[RejectCategory, tuple[str, ...]]] = [
    ("ca_expired", ("憑證過期", "憑證已過期", "ca expired", "certificate expired", "caexpired")),
    ("system_maintenance", ("系統維護", "維護中", "maintenance", "http 503")),
    ("rate_limited", ("過於頻繁", "頻率限制", "流量限制", "too many requests", "rate limit", "throttl", "http 429")),
    ("disposition_prepay_required", ("處置", "預收", "全額交割", "prepay", "disposition")),
    ("insufficient_sellable_qty", (
        "庫存不足", "可賣股數不足", "股數不足", "餘股不足", "現股不足", "賣出股數超過",
        "insufficient position", "insufficient shares", "not enough shares", "no position",
    )),
    ("cash_or_quota_limit", (
        "餘額不足", "金額不足", "額度不足", "超過額度", "交割款不足", "購買力不足", "資金不足",
        "insufficient funds", "insufficient buying power", "insufficient balance", "exceed credit",
    )),
    ("out_of_price_band", (
        "漲跌停", "漲停", "跌停", "超出價格", "價格超出", "price limit", "price band", "limit up", "limit down",
        "out of price range",
    )),
    ("market_closed", (
        "非交易時間", "非交易時段", "未開盤", "已收盤", "休市", "市場關閉", "暫停交易", "停止交易",
        "market closed", "market is closed", "not in trading", "outside trading",
    )),
]

# Non-counting categories still wait a little before the same side retries (never escalates, never pauses).
_RETRY_DELAY_SEC: dict[str, tuple[int, int]] = {  # (BUY, SELL)
    "market_closed": (60, 30),
    "out_of_price_band": (20, 15),
    "insufficient_sellable_qty": (60, 60),
    "cash_or_quota_limit": (120, 60),
    "disposition_prepay_required": (300, 120),
    "ca_expired": (600, 600),
    "rate_limited": (30, 20),
    "system_maintenance": (120, 60),
}


def classify_rejection(message: str = "", error_code: str = "") -> RejectCategory:
    code = (error_code or "").strip().lower()
    if code in _CODE_MAP:
        return _CODE_MAP[code]
    txt = (message or "").strip().lower()
    if not txt:
        return "other"
    for cat, kws in _KEYWORDS:
        if any(k in txt for k in kws):
            return cat
    return "other"


def is_counting_rejection(category: str) -> bool:
    return category == "other"


def non_counting_retry_delay_sec(category: str, side: str) -> int:
    buy_s, sell_s = _RETRY_DELAY_SEC.get(category, (30, 15))
    return sell_s if (side or "").upper() == "SELL" else buy_s
