"""Wave 2 (A4): Taiwan ex-dividend / ex-right detection helpers (pure + safe network fetches).

Open facts first: on a trading morning the exchange's contract `reference` must equal the previous trading day's
close. A gap of more than one tick means a corporate action priced into the reference. The free official schedules
tell a pure cash dividend ("息": share count unchanged -> scale every bot price by `reference / close`, cost basis
untouched) from anything that changes the share count ("權" / "權息" / split / capital reduction -> pause the bot
until the user confirms).

Both markets are covered (Phase 19 red-team P1-2): TWSE listed stocks (`TWT48U_ALL`) AND TPEx OTC stocks / OTC ETFs
such as bond ETFs `00679B` (TPEx ex-right / ex-dividend pre-announcement). The two schedules are merged into ONE
`{symbol: {"date", "kind"}}` map for `classify_corporate_action`. No schedule entry = unknown action (never guessed).
"""

from __future__ import annotations

import logging
import re
from typing import Any, Literal, Optional

from .market_hours import _parse_twse_date

logger = logging.getLogger(__name__)

TWT48U_URL = "https://openapi.twse.com.tw/v1/exchangeReport/TWT48U_ALL"
# Official TPEx OpenAPI endpoint returning HTTP 200 JSON (the `*_preannounce` paths answer 302 HTML).
# Row keys (official spelling, note the double "r"): ExRrightsExDividendDate (ROC "1151126"), ExRrightsExDividend,
# SecuritiesCompanyCode, CashDividend, StockDividendRatio.
TPEX_EXRIGHT_URLS: tuple[str, ...] = ("https://www.tpex.org.tw/openapi/v1/tpex_exright_prepost",)

CorpActionKind = Literal["cash_dividend", "rights", "unknown"]

# TWSE `TWT48U_ALL` (verified 1.8.0-era payload: Date "1151210", Code, Exdividend 息/權/權息, CashDividend,
# StockDividendRatio, SubscriptionRatio ...) + the usual TPEx OpenAPI spellings (SecuritiesCompanyCode, ...).
_CODE_KEYS = (
    "Code", "code", "SecuritiesCompanyCode", "CompanyCode", "StockCode", "SecurityCode", "Symbol",
    "股票代號", "證券代號", "代號", "公司代號",
)
_DATE_KEYS = (
    "ExRrightsExDividendDate", "Date", "date", "ExRightsExDividendDate", "ExRightExDividendDate", "ExDividendDate", "ExRightDate",
    "ExRightsDate", "除權除息日期", "除權息日期", "除權息交易日", "除權交易日", "除息交易日", "資料日期", "日期",
)
_KIND_KEYS = (
    "ExRrightsExDividend", "Exdividend", "ExDividend", "exdividend", "ExRightsExDividend", "ExRightExDividend", "ExRightsDividend",
    "Type", "Category", "除權息", "權/息", "權息", "除權息別", "類別", "除權息類別",
)
# Numeric hints (TPEx rows may carry amounts instead of a 權/息 label)
_CASH_HINTS = ("cashdividend", "cash_dividend", "現金股利", "現金股息", "息值", "現金")
_SHARE_HINTS = (
    "stockdividend", "stock_dividend", "subscription", "rights", "capitalincrease", "盈餘配股", "公積配股",
    "無償配股", "配股", "權值", "認購", "現金增資", "增資",
)
_CODE_RE = re.compile(r"^[0-9]{4}[0-9A-Z]{0,2}$")


def _first(row: dict[str, Any], keys: tuple[str, ...]) -> str:
    for k in keys:
        if k in row and row[k] not in (None, ""):
            return str(row[k]).strip()
    return ""


def _num(raw: Any) -> float:
    try:
        return float(str(raw).replace(",", "").strip() or 0.0)
    except (TypeError, ValueError):
        return 0.0


def _kind_from_label(label: str) -> str:
    txt = (label or "").strip()
    low = txt.lower()
    has_right = "權" in txt or "right" in low or low in ("xr", "dr")
    has_div = "息" in txt or "dividend" in low or low in ("xd", "dr")
    if has_right and has_div:
        return "權息"
    if has_right:
        return "權"
    if has_div:
        return "息"
    return ""


_NON_AMOUNT_HINTS = ("date", "日", "code", "代號", "name", "名稱", "time")


def _kind_from_amounts(row: dict[str, Any]) -> str:
    cash = share = 0.0
    for k, v in row.items():
        kl = str(k).lower()
        if any(h in kl for h in _NON_AMOUNT_HINTS):
            continue  # e.g. "ExRightsExDividendDate" = "1151208" is a date, never an amount
        if any(h in kl for h in _SHARE_HINTS):
            share = max(share, _num(v))
        elif any(h in kl for h in _CASH_HINTS):
            cash = max(cash, _num(v))
    if share > 0 and cash > 0:
        return "權息"
    if share > 0:
        return "權"
    if cash > 0:
        return "息"
    return ""


def _row_code(row: dict[str, Any]) -> str:
    code = _first(row, _CODE_KEYS).upper()
    if code:
        return code
    for k, v in row.items():
        kl = str(k).lower()
        if ("code" in kl or "代號" in kl) and _CODE_RE.match(str(v or "").strip().upper()):
            return str(v).strip().upper()
    return ""


def _row_date(row: dict[str, Any]):
    d = _parse_twse_date(_first(row, _DATE_KEYS))
    if d is not None:
        return d
    for k, v in row.items():
        kl = str(k).lower()
        if ("date" in kl or "日" in kl) and ("ex" in kl or "除" in kl):
            d = _parse_twse_date(v)
            if d is not None:
                return d
    return None


def _rows(payload: Any) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    if isinstance(payload, list):
        rows = [r for r in payload if isinstance(r, dict)]
    elif isinstance(payload, dict):
        fields = payload.get("fields") or []
        for raw in payload.get("data") or payload.get("aaData") or []:
            if isinstance(raw, (list, tuple)) and fields:
                rows.append({str(f): v for f, v in zip(fields, raw)})
            elif isinstance(raw, dict):
                rows.append(raw)
    return rows


def parse_ex_rights_schedule(payload: Any) -> dict[str, dict[str, str]]:
    """`{symbol: {"date": "YYYY-MM-DD", "kind": "息" | "權" | "權息"}}` from a TWSE `TWT48U(_ALL)` or TPEx ex-right
    pre-announcement JSON (OpenAPI list of dicts, or the rwd `{"fields": [...], "data": [[...]]}` shape).
    The kind comes from the 權/息 label, else from the cash / stock-dividend amounts. Unknown rows are skipped."""
    out: dict[str, dict[str, str]] = {}
    for r in _rows(payload):
        code = _row_code(r)
        d = _row_date(r)
        if not code or d is None:
            continue
        kind = _kind_from_label(_first(r, _KIND_KEYS)) or _kind_from_amounts(r)
        if kind:
            out[code] = {"date": d.isoformat(), "kind": kind}
    return out


def parse_twt48u(payload: Any) -> dict[str, dict[str, str]]:
    """Backward-compatible name for the TWSE parser (same tolerant parser)."""
    return parse_ex_rights_schedule(payload)


def _fetch_json(url: str, timeout_sec: float) -> Any:
    import httpx  # local import keeps the engine importable without network deps

    resp = httpx.get(url, timeout=timeout_sec, headers={"Accept": "application/json"})
    if resp.status_code != 200:
        return None
    return resp.json()


def fetch_twt48u_all(timeout_sec: float = 5.0) -> Optional[dict[str, dict[str, str]]]:
    """Fetch the free TWSE (listed) ex-right / ex-dividend schedule. None on ANY failure."""
    try:
        payload = _fetch_json(TWT48U_URL, timeout_sec)
        return None if payload is None else parse_ex_rights_schedule(payload)
    except Exception as exc:  # pragma: no cover - network
        logger.debug("TWT48U_ALL fetch failed: %s", exc)
        return None


def fetch_tpex_exright_preannounce(timeout_sec: float = 5.0) -> Optional[dict[str, dict[str, str]]]:
    """Fetch the free TPEx (OTC) ex-right / ex-dividend pre-announcement. None on ANY failure."""
    for url in TPEX_EXRIGHT_URLS:
        try:
            payload = _fetch_json(url, timeout_sec)
        except Exception as exc:  # pragma: no cover - network
            logger.debug("TPEx ex-right fetch failed (%s): %s", url, exc)
            continue
        if payload is None:
            continue
        parsed = parse_ex_rights_schedule(payload)
        if parsed or isinstance(payload, list):
            return parsed
    return None


def merge_ex_rights_schedules(*schedules: Optional[dict[str, dict[str, str]]]) -> Optional[dict[str, dict[str, str]]]:
    """One lookup table for both markets. None only when EVERY source failed (callers then treat it as unknown)."""
    merged: dict[str, dict[str, str]] = {}
    any_ok = False
    for sch in schedules:
        if sch is None:
            continue
        any_ok = True
        for code, rec in sch.items():
            merged.setdefault(str(code).upper(), rec)
    return merged if any_ok else None


def fetch_tw_ex_rights_schedule(timeout_sec: float = 5.0) -> Optional[dict[str, dict[str, str]]]:
    """TWSE `TWT48U_ALL` + TPEx pre-announcement merged (listed + OTC symbols, e.g. bond ETF 00679B)."""
    return merge_ex_rights_schedules(fetch_twt48u_all(timeout_sec), fetch_tpex_exright_preannounce(timeout_sec))


def classify_corporate_action(
    symbol: str, date_iso: str, schedule: Optional[dict[str, dict[str, str]]]
) -> CorpActionKind:
    """Pure cash dividend only when the schedule explicitly says "息" for that symbol on that date."""
    rec = (schedule or {}).get((symbol or "").upper())
    if not rec or rec.get("date") != date_iso:
        return "unknown"
    return "cash_dividend" if rec.get("kind") == "息" else "rights"
