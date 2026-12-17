"""US & Taiwan Equity Market Session Clocks (automatic EST/EDT DST & TWSE holidays) for SinoPac RTH compensation."""

from __future__ import annotations

import logging
import re
import threading
from dataclasses import dataclass
from datetime import date, datetime, time, timedelta, timezone
from typing import Any, Iterable, Literal, Optional
from zoneinfo import ZoneInfo

logger = logging.getLogger(__name__)

ET_TZ = ZoneInfo("America/New_York")
TW_TZ = ZoneInfo("Asia/Taipei")

MarketCode = Literal["US", "TW"]

SessionCode = Literal[
    "rth",
    "rth_open_buffer",
    "pre_market",
    "after_hours",
    "overnight_23h",
    "settlement_pause",
    "weekend",
    "holiday",
]


# Official TWSE/TPEx post-seal settlement-only days (no equity trading, BUT bank T+2 settlement DOES occur!)
_TWSE_SETTLEMENT_ONLY_DAYS_BY_YEAR: dict[int, frozenset[date]] = {
    2025: frozenset({date(2025, 1, 23), date(2025, 1, 24)}),
    2026: frozenset({date(2026, 2, 12), date(2026, 2, 13)}),
    2027: frozenset({date(2027, 2, 2), date(2027, 2, 3)}),
}

# Official TWSE/TPEx full-day non-trading weekdays (including post-seal settlement-only days before Lunar New Year)
_TWSE_HOLIDAYS_BY_YEAR: dict[int, frozenset[date]] = {
    2025: frozenset(
        {
            date(2025, 1, 1),   # 元旦
            date(2025, 1, 23),  # 封關後僅交割無交易
            date(2025, 1, 24),  # 封關後僅交割無交易
            date(2025, 1, 27),  # 農曆春節調整放假
            date(2025, 1, 28),  # 除夕
            date(2025, 1, 29),  # 春節初一
            date(2025, 1, 30),  # 春節初二
            date(2025, 1, 31),  # 春節初三
            date(2025, 2, 28),  # 和平紀念日
            date(2025, 4, 3),   # 兒童節補假
            date(2025, 4, 4),   # 清明節
            date(2025, 5, 1),   # 勞動節
            date(2025, 5, 30),  # 端午節補假
            date(2025, 9, 29),  # 教師節補假
            date(2025, 10, 6),  # 中秋節
            date(2025, 10, 10), # 國慶日
            date(2025, 10, 24), # 台灣光復節補假
            date(2025, 12, 25), # 行憲紀念日
        }
    ),
    2026: frozenset(
        {
            date(2026, 1, 1),   # 元旦
            date(2026, 2, 12),  # 封關後僅交割無交易
            date(2026, 2, 13),  # 封關後僅交割無交易
            date(2026, 2, 16),  # 除夕
            date(2026, 2, 17),  # 春節初一
            date(2026, 2, 18),  # 春節初二
            date(2026, 2, 19),  # 春節初三
            date(2026, 2, 20),  # 春節初四補假
            date(2026, 2, 27),  # 和平紀念日補假
            date(2026, 4, 3),   # 兒童節補假
            date(2026, 4, 6),   # 清明節補假
            date(2026, 5, 1),   # 勞動節
            date(2026, 6, 19),  # 端午節
            date(2026, 9, 25),  # 中秋節
            date(2026, 9, 28),  # 教師節
            date(2026, 10, 9),  # 國慶日補假
            date(2026, 10, 26), # 台灣光復節補假
            date(2026, 12, 25), # 行憲紀念日
        }
    ),
    2027: frozenset(
        {
            date(2027, 1, 1),   # 元旦
            date(2027, 2, 2),   # 封關後僅交割無交易
            date(2027, 2, 3),   # 封關後僅交割無交易
            date(2027, 2, 4),   # 農曆春節前一日
            date(2027, 2, 5),   # 除夕
            date(2027, 2, 8),   # 春節初三
            date(2027, 2, 9),   # 春節補假
            date(2027, 2, 10),  # 春節補假
            date(2027, 3, 1),   # 和平紀念日補假
            date(2027, 4, 5),   # 兒童節及清明節
            date(2027, 4, 6),   # 兒童節補假（4/4 週日順延）
            date(2027, 4, 30),  # 勞動節補假
            date(2027, 6, 9),   # 端午節
            date(2027, 9, 15),  # 中秋節
            date(2027, 9, 28),  # 教師節
            date(2027, 10, 11), # 國慶日補假
            date(2027, 10, 25), # 台灣光復節
            date(2027, 12, 24), # 行憲紀念日補假
            date(2027, 12, 31), # 2028 元旦補假（1/1 週六提前）
        }
    ),
}


def _observed_date(d: date) -> date:
    if d.weekday() == 5:  # Saturday -> Friday
        return d - timedelta(days=1)
    if d.weekday() == 6:  # Sunday -> Monday
        return d + timedelta(days=1)
    return d


def _nth_weekday(year: int, month: int, weekday: int, n: int) -> date:
    first = date(year, month, 1)
    offset = (weekday - first.weekday()) % 7
    return first + timedelta(days=offset + (n - 1) * 7)


def _last_weekday(year: int, month: int, weekday: int) -> date:
    if month == 12:
        nxt = date(year + 1, 1, 1)
    else:
        nxt = date(year, month + 1, 1)
    last = nxt - timedelta(days=1)
    offset = (last.weekday() - weekday) % 7
    return last - timedelta(days=offset)


def _good_friday(year: int) -> date:
    """Anonymous Gregorian algorithm for Easter Sunday minus 2 days."""
    a = year % 19
    b = year // 100
    c = year % 100
    d = b // 4
    e = b % 4
    f = (b + 8) // 25
    g = (b - f + 1) // 3
    h = (19 * a + b - d - g + 15) % 30
    i = c // 4
    k = c % 4
    l = (32 + 2 * e + 2 * i - h - k) % 7
    m = (a + 11 * h + 22 * l) // 451
    month = (h + l - 7 * m + 114) // 31
    day = ((h + l - 7 * m + 114) % 31) + 1
    return date(year, month, day) - timedelta(days=2)


def get_nyse_holidays(year: int) -> set[date]:
    """Return full-day NYSE market holidays for a given year (official NYSE Rule 7.2 observed dates).

    Note: Per NYSE Rule 7.2, when Jan 1 falls on a Saturday (e.g. 2022, 2028), NYSE does NOT close
    on the preceding Friday Dec 31 (accounting year-end), so Dec 31 is a normal trading day.
    """
    jan1 = date(year, 1, 1)
    hols = {
        _nth_weekday(year, 1, 0, 3),       # MLK Day (3rd Mon Jan)
        _nth_weekday(year, 2, 0, 3),       # Presidents' Day (3rd Mon Feb)
        _good_friday(year),                # Good Friday
        _last_weekday(year, 5, 0),         # Memorial Day (last Mon May)
        _observed_date(date(year, 6, 19)), # Juneteenth
        _observed_date(date(year, 7, 4)),  # Independence Day
        _nth_weekday(year, 9, 0, 1),       # Labor Day (1st Mon Sep)
        _nth_weekday(year, 11, 3, 4),      # Thanksgiving (4th Thu Nov)
        _observed_date(date(year, 12, 25)),# Christmas Day
    }
    if jan1.weekday() == 6:  # Sunday -> observed Monday Jan 2
        hols.add(date(year, 1, 2))
    elif jan1.weekday() < 5:  # Weekday -> Jan 1
        hols.add(jan1)
    # Saturday Jan 1 has no weekday closure under NYSE Rule 7.2
    return hols


def is_nyse_holiday(d: date) -> bool:
    return d in get_nyse_holidays(d.year)


def is_nyse_early_close(d: date) -> bool:
    """Return True for standard NYSE 13:00 ET early-close days (Black Friday, Christmas Eve, July 3)."""
    if d.weekday() >= 5 or is_nyse_holiday(d):
        return False
    thanksgiving = _nth_weekday(d.year, 11, 3, 4)
    if d == thanksgiving + timedelta(days=1):
        return True
    if d == date(d.year, 12, 24) and d.weekday() < 5:
        return True
    if d == date(d.year, 7, 3) and d.weekday() < 5:
        return True
    return False


def is_nyse_trading_day(d: date) -> bool:
    return d.weekday() < 5 and not is_nyse_holiday(d)


def prev_nyse_trading_day(d: date) -> date:
    """Return the most recent NYSE trading day strictly before `d`."""
    cur = d - timedelta(days=1)
    while not is_nyse_trading_day(cur):
        cur -= timedelta(days=1)
    return cur


def effective_market_et_date(now_utc: Optional[datetime] = None) -> str:
    """R3-P3-1 / R3-P2-1: Return the latest NYSE trading day whose 09:30 ET open has already arrived (`YYYY-MM-DD`).
    - On a NYSE trading day at/after 09:30 ET -> today's ET date.
    - Before 09:30 ET (pre-market / early overnight) or on weekends/holidays -> previous NYSE trading day!
    """
    ref_utc = now_utc or datetime.now(timezone.utc)
    if ref_utc.tzinfo is None:
        ref_utc = ref_utc.replace(tzinfo=timezone.utc)
    now_et = ref_utc.astimezone(ET_TZ)
    today_et = now_et.date()
    if is_nyse_trading_day(today_et) and now_et.time() >= time(9, 30):
        return today_et.isoformat()
    return prev_nyse_trading_day(today_et).isoformat()


def effective_market_et_date_from_iso(iso_str: str) -> str:
    """Convert an ISO timestamp (or YYYY-MM-DD string) into its effective NYSE RTH session ET date (09:30 ET cutoff)."""
    s = str(iso_str or "").strip()
    if not s:
        return ""
    if len(s) == 10 and s[4] == "-" and s[7] == "-":
        return s
    try:
        dt = datetime.fromisoformat(s)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return effective_market_et_date(dt)
    except Exception:
        return ""


def quote_trade_et_date_from_iso(iso_str: str) -> str:
    """R5-P2-3: Convert a real quote's trade timestamp into its split-applicable NYSE session date:
    - On a NYSE trading day at or after 04:00 ET (US pre-market / RTH / after-hours): returns that day's ET date
      because pre-market trades on an ex-date already trade at post-split prices!
    - Before 04:00 ET (00:00-03:59 ET overnight) or on weekends/holidays: returns the previous NYSE trading day!
    """
    s = str(iso_str or "").strip()
    if not s:
        return ""
    if len(s) == 10 and s[4] == "-" and s[7] == "-":
        return s
    try:
        dt = datetime.fromisoformat(s)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        dt_et = dt.astimezone(ET_TZ)
        d = dt_et.date()
        if is_nyse_trading_day(d) and dt_et.time() >= time(4, 0):
            return d.isoformat()
        return prev_nyse_trading_day(d).isoformat()
    except Exception:
        return ""


def get_us_settlement_holidays(year: int) -> set[date]:
    """US DTCC / Federal Reserve bank settlement holidays (NYSE holidays + Columbus Day + Veterans Day).
    NYSE stays open on Columbus Day (2nd Mon Oct) and Veterans Day (Nov 11), but equities do NOT settle!
    Per Federal Reserve Bank / Fedwire rules: Saturday Nov 11 keeps Friday Nov 10 open; Sunday Nov 11 closes Mon Nov 12.
    """
    hols = set(get_nyse_holidays(year))
    hols.add(_nth_weekday(year, 10, 0, 2))  # Columbus Day (2nd Mon Oct)
    nov11 = date(year, 11, 11)
    if nov11.weekday() == 6:  # Sunday -> observed Monday Nov 12
        hols.add(date(year, 11, 12))
    elif nov11.weekday() < 5:  # Weekday -> Nov 11
        hols.add(nov11)
    return hols


def is_us_settlement_day(d: date) -> bool:
    return d.weekday() < 5 and d not in get_us_settlement_holidays(d.year)


def us_add_settlement_days(d: date, n: int) -> date:
    """Advance `d` by `n` US bank/DTCC settlement days (skipping weekends, NYSE holidays, Columbus Day & Veterans Day)."""
    cur = d
    rem = max(int(n), 0)
    while rem > 0:
        cur += timedelta(days=1)
        if is_us_settlement_day(cur):
            rem -= 1
    return cur


def us_equity_fill_settlement_date(
    fill_created_at_iso: str,
    *,
    extra_business_days: int = 0,
    extra_calendar_days: int = 0,
) -> Optional[date]:
    """Compute US T+1 equity settlement date in America/New_York using the US bank/DTCC settlement calendar.
    - Trade date uses NYSE trading days (e.g. Fri Oct 9 or Columbus Day Mon Oct 12 both trade on NYSE).
    - Settlement date advances by US settlement days (skipping weekends, NYSE holidays, Columbus Day & Veterans Day):
      so Fri Oct 9, 2026 AND Mon Oct 12, 2026 BOTH settle Tue Oct 13, 2026!
    - `extra_business_days` & `extra_calendar_days` add conservative posting margins (e.g. Taiwan Lunar New Year
      week-long bank closures on upward cash sync guards).
    """
    if not fill_created_at_iso:
        return None
    try:
        dt = datetime.fromisoformat(fill_created_at_iso)
    except Exception:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    dt_et = dt.astimezone(ET_TZ)
    trade_d = dt_et.date()
    while not is_nyse_trading_day(trade_d):
        trade_d += timedelta(days=1)
    settle_d = us_add_settlement_days(trade_d, 1 + max(int(extra_business_days), 0))
    if extra_calendar_days > 0:
        settle_d = settle_d + timedelta(days=int(extra_calendar_days))
    return settle_d


def is_us_equity_fill_unsettled(
    fill_created_at_iso: str,
    action: str,
    *,
    now_utc: Optional[datetime] = None,
    buy_extra_business_days: int = 0,
    buy_extra_calendar_days: int = 0,
) -> bool:
    """Determine if a US equity fill is still within its US bank/DTCC T+1 settlement window:
    - BUY fills (payable protection): conservatively unsettled WHILE `now_et.date() <= settle_date`
      (pass `buy_extra_business_days=1, buy_extra_calendar_days=10` on upward sync guards to cover
      both US bank holidays and week-long Taiwan Lunar New Year bank closures!).
    - SELL fills (unposted credit): ONLY treated as unsettled STRICTLY BEFORE T+1 settlement date arrives
      (`now_et.date() < settle_date`), so settled sales NEVER grant stale credit!
    """
    ref_utc = now_utc or datetime.now(timezone.utc)
    if ref_utc.tzinfo is None:
        ref_utc = ref_utc.replace(tzinfo=timezone.utc)
    now_et_d = ref_utc.astimezone(ET_TZ).date()
    act = (action or "").upper()
    if act == "BUY":
        settle_d = us_equity_fill_settlement_date(
            fill_created_at_iso,
            extra_business_days=buy_extra_business_days,
            extra_calendar_days=buy_extra_calendar_days,
        )
        if settle_d is None:
            # Fail conservative on unparseable timestamp for BUY
            return True
        return now_et_d <= settle_d
    # SELL
    settle_d = us_equity_fill_settlement_date(fill_created_at_iso, extra_business_days=0, extra_calendar_days=0)
    if settle_d is None:
        return False
    return now_et_d < settle_d


@dataclass
class MarketSessionInfo:
    session: SessionCode
    label_zh: str
    is_rth: bool
    is_open_buffer: bool
    can_execute_rth_now: bool
    is_preopen_digest_window: bool
    is_dst: bool
    rth_hours_tw: str
    et_time_str: str
    tw_time_str: str
    next_rth_exec_tw: str
    next_rth_exec_iso: str
    seconds_until_rth_exec: int
    open_buffer_minutes: int
    et_date_str: str = ""
    effective_et_date_str: str = ""
    market: MarketCode = "US"
    # TW 13:25–13:30 closing call auction: only LMT/ROD participates (no MKT/IOC/FOK, no pointless cancel/replace)
    is_closing_auction: bool = False
    # Wave 2 (B7): TW 08:30–09:00 pre-open call auction — real ROD limit orders are sent (no 2-minute buffer)
    is_preopen_auction: bool = False

    def to_dict(self) -> dict:
        return {
            "session": self.session,
            "label_zh": self.label_zh,
            "is_rth": self.is_rth,
            "is_open_buffer": self.is_open_buffer,
            "can_execute_rth_now": self.can_execute_rth_now,
            "is_preopen_digest_window": self.is_preopen_digest_window,
            "is_dst": self.is_dst,
            "rth_hours_tw": self.rth_hours_tw,
            "et_time_str": self.et_time_str,
            "tw_time_str": self.tw_time_str,
            "next_rth_exec_tw": self.next_rth_exec_tw,
            "next_rth_exec_iso": self.next_rth_exec_iso,
            "seconds_until_rth_exec": self.seconds_until_rth_exec,
            "open_buffer_minutes": self.open_buffer_minutes,
            "et_date_str": self.et_date_str,
            "effective_et_date_str": self.effective_et_date_str,
            "market": self.market,
            "is_closing_auction": self.is_closing_auction,
            "is_preopen_auction": self.is_preopen_auction,
        }


def effective_market_et_date_for_session(session: MarketSessionInfo) -> str:
    """R3-P3-1 / R3-P2-1: Derive effective NYSE session date from `MarketSessionInfo` (respects frozen test sessions!).
    Before 09:30 ET on a trading day (pre_market, early overnight_23h, or weekend/holiday), returns the previous
    NYSE trading session date so pre-open ETF creation/rebasing on a split ex-date does NOT miss that day's split!
    """
    explicit = (getattr(session, "effective_et_date_str", "") or "").strip()
    if explicit:
        return explicit
    raw_d = (getattr(session, "et_date_str", "") or "").strip()
    is_tw = getattr(session, "market", "US") == "TW"
    if not raw_d:
        return effective_market_tw_date() if is_tw else effective_market_et_date()
    try:
        d = date.fromisoformat(raw_d)
    except Exception:
        return raw_d
    sess = getattr(session, "session", "")
    trading_fn = is_twse_trading_day if is_tw else is_nyse_trading_day
    prev_fn = prev_twse_trading_day if is_tw else prev_nyse_trading_day
    if sess in ("weekend", "holiday") or not trading_fn(d):
        return prev_fn(d).isoformat()
    if sess == "pre_market":
        return prev_fn(d).isoformat()
    if sess in ("rth", "rth_open_buffer", "after_hours"):
        return d.isoformat()
    # overnight_23h / settlement_pause: check HH:MM ET (20:00-23:59 is same trading day; 00:00-09:29 is pre-open!)
    t_str = (getattr(session, "et_time_str", "") or "").strip()
    try:
        hm = t_str.split()[0]
        hh_s, mm_s = hm.split(":", 1)
        if (int(hh_s), int(mm_s)) < (9, 30):
            return prev_nyse_trading_day(d).isoformat()
        return d.isoformat()
    except Exception:
        return prev_nyse_trading_day(d).isoformat()


def target_trading_date_for_session(session: MarketSessionInfo, market: MarketCode) -> str:
    """Market-local trading date an order reserved right now is meant for: today until the close,
    otherwise the next trading day (TW 08:30–09:00 pre-open already counts as today)."""
    if not (getattr(session, "is_rth", False) or getattr(session, "can_execute_rth_now", False)):
        try:
            nxt = datetime.fromisoformat(getattr(session, "next_rth_exec_iso", "") or "")
            return nxt.astimezone(TW_TZ if market == "TW" else ET_TZ).strftime("%Y-%m-%d")
        except (TypeError, ValueError):
            pass
    return str(getattr(session, "et_date_str", "") or "")


def _next_rth_exec_dt(now_et: datetime, buffer_minutes: int) -> datetime:
    """Return the next US RTH execution datetime (09:30 ET + buffer_minutes) on a valid NYSE trading day."""
    exec_time = (datetime(2000, 1, 1, 9, 30) + timedelta(minutes=buffer_minutes)).time()
    candidate = now_et.replace(
        hour=exec_time.hour,
        minute=exec_time.minute,
        second=0,
        microsecond=0,
    )
    if is_nyse_trading_day(now_et.date()) and now_et < candidate:
        return candidate

    days_ahead = 1
    while True:
        nxt = (now_et + timedelta(days=days_ahead)).replace(
            hour=exec_time.hour,
            minute=exec_time.minute,
            second=0,
            microsecond=0,
        )
        if is_nyse_trading_day(nxt.date()):
            return nxt
        days_ahead += 1


def get_us_market_session(
    now_utc: Optional[datetime] = None,
    open_buffer_minutes: int = 2,
) -> MarketSessionInfo:
    """Classify the current US 23/5 market session vs SinoPac RTH execution window (NYSE holidays aware)."""
    buf = max(0, min(int(open_buffer_minutes), 30))
    ref_utc = now_utc or datetime.now(timezone.utc)
    if ref_utc.tzinfo is None:
        ref_utc = ref_utc.replace(tzinfo=timezone.utc)

    now_et = ref_utc.astimezone(ET_TZ)
    now_tw = ref_utc.astimezone(TW_TZ)
    today_et = now_et.date()
    is_dst = bool(now_et.dst() and now_et.dst().total_seconds() > 0)
    early_close = is_nyse_early_close(today_et)
    rth_close = time(13, 0) if early_close else time(16, 0)
    rth_hours_tw = (
        ("21:30–01:00 (夏令半日)" if is_dst else "22:30–02:00 (冬令半日)")
        if early_close
        else ("21:30–04:00 (夏令)" if is_dst else "22:30–05:00 (冬令)")
    )

    wd = now_et.weekday()  # 0=Mon .. 6=Sun
    t = now_et.time()
    rth_open = time(9, 30)
    rth_exec_start = (datetime(2000, 1, 1, 9, 30) + timedelta(minutes=buf)).time()

    is_rth = False
    is_open_buffer = False
    can_exec = False
    is_digest = False

    if wd == 5 or (wd == 4 and t >= time(20, 0)) or (wd == 6 and t < time(21, 0)):
        session: SessionCode = "weekend"
        label = "週末休市"
    elif is_nyse_holiday(today_et):
        session = "holiday"
        label = "美股國定假日休市（待機補償）"
    elif wd == 6 and t >= time(21, 0):
        session = "overnight_23h"
        label = "美股 23H 夜盤時段（正規盤外待機補償）"
    elif time(20, 0) <= t < time(21, 0):
        session = "settlement_pause"
        label = "美股每日結算空檔"
    elif t >= time(21, 0) or t < time(4, 0):
        session = "overnight_23h"
        label = "美股 23H 夜盤時段（正規盤外待機補償）"
    elif time(4, 0) <= t < rth_open:
        session = "pre_market"
        label = "美股盤前（正規盤外待機補償）"
        is_digest = time(9, 15) <= t < rth_open
    elif rth_open <= t < rth_close:
        is_rth = True
        if buf > 0 and t < rth_exec_start:
            session = "rth_open_buffer"
            is_open_buffer = True
            can_exec = False
            label = f"正規開盤防插針緩衝 ({buf}分)"
        else:
            session = "rth"
            can_exec = True
            label = "美股半日正規盤中（13:00 ET 收盤）" if early_close else "美股正規盤中（可即時送單）"
    else:
        session = "after_hours"
        label = "美股盤後（正規盤外待機補償）"

    next_exec_et = _next_rth_exec_dt(now_et, buf)
    next_exec_tw = next_exec_et.astimezone(TW_TZ)
    sec_until = 0 if can_exec else max(int((next_exec_et - now_et).total_seconds()), 0)

    if next_exec_tw.date() == now_tw.date():
        next_tw_str = f"今日 {next_exec_tw.strftime('%H:%M')}"
    elif next_exec_tw.date() == (now_tw.date() + timedelta(days=1)):
        next_tw_str = f"明日 {next_exec_tw.strftime('%H:%M')}"
    else:
        next_tw_str = next_exec_tw.strftime("%m/%d %H:%M")

    eff_et_date = (
        today_et.isoformat()
        if (is_nyse_trading_day(today_et) and t >= rth_open)
        else prev_nyse_trading_day(today_et).isoformat()
    )

    return MarketSessionInfo(
        session=session,
        label_zh=label,
        is_rth=is_rth,
        is_open_buffer=is_open_buffer,
        can_execute_rth_now=can_exec,
        is_preopen_digest_window=is_digest,
        is_dst=is_dst,
        rth_hours_tw=rth_hours_tw,
        et_time_str=now_et.strftime("%H:%M ET"),
        tw_time_str=now_tw.strftime("%H:%M TW"),
        next_rth_exec_tw=next_tw_str,
        next_rth_exec_iso=next_exec_et.astimezone(timezone.utc).isoformat(),
        seconds_until_rth_exec=sec_until,
        open_buffer_minutes=buf,
        et_date_str=today_et.isoformat(),
        effective_et_date_str=eff_et_date,
        market="US",
    )


# ---------- Taiwan Stock (TWSE / TPEx) Market Clock & T+2 Settlement ----------


# Market facts beat the static calendar:
# - `_DYNAMIC_*`: official TWSE `holidaySchedule` sync (authoritative for a year once loaded).
# - `_OBSERVED_TWSE_CLOSURES`: unscheduled closures observed live (typhoon days): no trading AND no settlement.
_CAL_LOCK = threading.RLock()
_DYNAMIC_TWSE_HOLIDAYS: dict[int, frozenset[date]] = {}
_DYNAMIC_TWSE_SETTLEMENT_ONLY: dict[int, frozenset[date]] = {}
_OBSERVED_TWSE_CLOSURES: set[date] = set()


def get_twse_holidays(year: int) -> set[date]:
    """TWSE/TPEx full-day non-trading weekdays: official synced schedule > static table, plus observed closures.
    Years with neither have NO guessed holidays (a partial solar-only guess silently missed Lunar holidays);
    the live open-fact detector then catches any unexpected closure."""
    with _CAL_LOCK:
        base = _DYNAMIC_TWSE_HOLIDAYS.get(year)
        if base is None:
            base = _TWSE_HOLIDAYS_BY_YEAR.get(year, frozenset())
        observed = {d for d in _OBSERVED_TWSE_CLOSURES if d.year == year}
    return set(base) | observed


def twse_calendar_source(year: int) -> Literal["dynamic", "static", "unknown"]:
    with _CAL_LOCK:
        if year in _DYNAMIC_TWSE_HOLIDAYS:
            return "dynamic"
    return "static" if year in _TWSE_HOLIDAYS_BY_YEAR else "unknown"


def register_observed_twse_closure(d: date) -> bool:
    """Record a live-observed unscheduled TWSE closure (e.g. typhoon). Returns True if newly added."""
    with _CAL_LOCK:
        if d in _OBSERVED_TWSE_CLOSURES:
            return False
        _OBSERVED_TWSE_CLOSURES.add(d)
        return True


def unregister_observed_twse_closure(d: date) -> None:
    with _CAL_LOCK:
        _OBSERVED_TWSE_CLOSURES.discard(d)


def observed_twse_closures() -> set[date]:
    with _CAL_LOCK:
        return set(_OBSERVED_TWSE_CLOSURES)


def set_dynamic_twse_calendar(year: int, holidays: Iterable[date], settlement_only: Iterable[date] = ()) -> None:
    hol = frozenset(d for d in holidays if d.year == year)
    so = frozenset(d for d in settlement_only if d.year == year)
    with _CAL_LOCK:
        _DYNAMIC_TWSE_HOLIDAYS[year] = hol | so
        _DYNAMIC_TWSE_SETTLEMENT_ONLY[year] = so


def clear_dynamic_twse_calendar(year: Optional[int] = None) -> None:
    with _CAL_LOCK:
        if year is None:
            _DYNAMIC_TWSE_HOLIDAYS.clear()
            _DYNAMIC_TWSE_SETTLEMENT_ONLY.clear()
        else:
            _DYNAMIC_TWSE_HOLIDAYS.pop(year, None)
            _DYNAMIC_TWSE_SETTLEMENT_ONLY.pop(year, None)


def _parse_twse_date(raw: Any) -> Optional[date]:
    s = str(raw or "").strip()
    m = (
        re.match(r"^(\d{3})(\d{2})(\d{2})$", s)  # ROC 1150101
        or re.match(r"^(\d{4})(\d{2})(\d{2})$", s)  # 20260101
        or re.match(r"^(\d{2,4})[-/](\d{1,2})[-/](\d{1,2})$", s)  # 2026-01-01 / 115/01/01
    )
    if not m:
        return None
    y, mo, dd = int(m.group(1)), int(m.group(2)), int(m.group(3))
    if y < 1911:
        y += 1911  # ROC year
    try:
        return date(y, mo, dd)
    except ValueError:
        return None


def parse_twse_holiday_schedule(payload: Any) -> tuple[set[date], set[date]]:
    """Parse TWSE `holidaySchedule` JSON (rwd `{"data": [[name, date, wd, desc], ...]}` or OpenAPI
    `[{"Name", "Date", "Description"}]`) into `(non_trading_weekdays, settlement_only_days)`.
    "開始交易 / 最後交易" marker rows are trading days and are skipped."""
    rows: list[tuple[str, Any, str]] = []
    if isinstance(payload, dict):
        for r in payload.get("data") or []:
            if isinstance(r, (list, tuple)) and len(r) >= 2:
                rows.append((str(r[0]), r[1], str(r[3]) if len(r) > 3 else ""))
    elif isinstance(payload, list):
        for r in payload:
            if isinstance(r, dict):
                rows.append((str(r.get("Name") or r.get("名稱") or ""), r.get("Date") or r.get("日期"),
                             str(r.get("Description") or r.get("說明") or "")))
    holidays: set[date] = set()
    settle_only: set[date] = set()
    for name, raw_d, desc in rows:
        d = _parse_twse_date(raw_d)
        if d is None or d.weekday() >= 5:
            continue
        txt = f"{name} {desc}"
        if "開始交易" in txt or "最後交易" in txt:
            continue
        if "結算交割" in txt and ("無交易" in txt or "僅辦理" in txt):
            settle_only.add(d)
        else:
            holidays.add(d)
    return holidays, settle_only


def fetch_twse_holiday_schedule(year: int, timeout_sec: float = 5.0) -> Optional[tuple[set[date], set[date]]]:
    """Fetch the free official TWSE holiday schedule; returns None on ANY failure (callers keep static data)."""
    try:
        import httpx  # local import: market_hours stays dependency-light
    except Exception:
        return None
    urls = [
        ("https://www.twse.com.tw/rwd/zh/holidaySchedule/holidaySchedule", {"date": f"{year}0101", "response": "json"}),
        ("https://www.twse.com.tw/holidaySchedule/holidaySchedule", {"response": "json", "queryYear": str(year - 1911)}),
    ]
    for url, params in urls:
        try:
            resp = httpx.get(url, params=params, timeout=timeout_sec)
            if resp.status_code != 200:
                continue
            hol, so = parse_twse_holiday_schedule(resp.json())
            hol = {d for d in hol if d.year == year}
            so = {d for d in so if d.year == year}
            if len(hol) >= 5:  # sanity: a real yearly schedule has many entries
                return hol, so
        except Exception as exc:
            logger.debug("TWSE holidaySchedule fetch failed (%s): %s", url, exc)
    return None


def is_sinopac_maintenance_window(now_utc: Optional[datetime] = None) -> bool:
    """SinoPac daily system maintenance (06:00–08:00 Asia/Taipei): disconnects there are expected, reconnect silently."""
    ref = now_utc or datetime.now(timezone.utc)
    if ref.tzinfo is None:
        ref = ref.replace(tzinfo=timezone.utc)
    t = ref.astimezone(TW_TZ).time()
    return time(6, 0) <= t < time(8, 0)


def is_tw_closing_auction(now_utc: Optional[datetime] = None) -> bool:
    ref = now_utc or datetime.now(timezone.utc)
    if ref.tzinfo is None:
        ref = ref.replace(tzinfo=timezone.utc)
    now_tw = ref.astimezone(TW_TZ)
    return is_twse_trading_day(now_tw.date()) and time(13, 25) <= now_tw.time() < time(13, 30)


def market_close_datetime(market: MarketCode, session_date: date) -> datetime:
    """Regular-session close (tz-aware) of `session_date` for the market: TW 13:30; US 16:00 (13:00 early close)."""
    if market == "TW":
        return datetime(session_date.year, session_date.month, session_date.day, 13, 30, tzinfo=TW_TZ)
    hh = 13 if is_nyse_early_close(session_date) else 16
    return datetime(session_date.year, session_date.month, session_date.day, hh, 0, tzinfo=ET_TZ)


def decide_tw_market_open_state(
    now_tw: datetime,
    *,
    contract_fresh_today: bool,
    real_tick_after_open: bool,
    snapshot_today_activity: Optional[bool] = None,
) -> Literal["open", "closed", "pending"]:
    """Open facts beat the calendar: a real (non-simtrade) print after 09:00, or a snapshot showing today's trading,
    proves the market opened.

    "closed" (typhoon / unscheduled closure) needs POSITIVE evidence of no trading: a successful snapshot of the
    heartbeat contract that explicitly shows no trade today (`snapshot_today_activity is False`). A missing answer
    (`None`: broker disconnected / restarting / probe throttled) never closes the day — a stale contract alone is
    exactly what a disconnected broker looks like. With that snapshot: from 09:05 when today's contract never
    arrived either, otherwise from 09:15."""
    if real_tick_after_open or snapshot_today_activity is True:
        return "open"
    t = now_tw.time()
    if t < time(9, 5) or snapshot_today_activity is not False:
        return "pending"
    if not contract_fresh_today:
        return "closed"
    if t >= time(9, 15):
        return "closed"
    return "pending"


def is_twse_holiday(d: date) -> bool:
    return d in get_twse_holidays(d.year)


def is_twse_trading_day(d: date) -> bool:
    return d.weekday() < 5 and not is_twse_holiday(d)


def is_twse_scheduled_trading_day(d: date) -> bool:
    """Trading day per the official / static holiday schedule ONLY (ignores live-observed closures), so a closure
    that was observed wrongly (broker outage, restart) can still be proven open and reverted the same day."""
    if d.weekday() >= 5:
        return False
    with _CAL_LOCK:
        base = _DYNAMIC_TWSE_HOLIDAYS.get(d.year)
        if base is None:
            base = _TWSE_HOLIDAYS_BY_YEAR.get(d.year, frozenset())
    return d not in base


def prev_twse_trading_day(d: date) -> date:
    """Return the most recent TWSE trading day strictly before `d`."""
    cur = d - timedelta(days=1)
    while not is_twse_trading_day(cur):
        cur -= timedelta(days=1)
    return cur


def effective_market_tw_date(now_utc: Optional[datetime] = None) -> str:
    """Return the latest TWSE trading day whose 09:00 TW open has already arrived (`YYYY-MM-DD`)."""
    ref_utc = now_utc or datetime.now(timezone.utc)
    if ref_utc.tzinfo is None:
        ref_utc = ref_utc.replace(tzinfo=timezone.utc)
    now_tw = ref_utc.astimezone(TW_TZ)
    today_tw = now_tw.date()
    if is_twse_trading_day(today_tw) and now_tw.time() >= time(9, 0):
        return today_tw.isoformat()
    return prev_twse_trading_day(today_tw).isoformat()


def effective_market_tw_date_from_iso(iso_str: str) -> str:
    s = str(iso_str or "").strip()
    if not s:
        return ""
    if len(s) == 10 and s[4] == "-" and s[7] == "-":
        return s
    try:
        dt = datetime.fromisoformat(s)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return effective_market_tw_date(dt)
    except Exception:
        return ""


def effective_market_date_from_iso(iso_str: str, market: MarketCode = "US") -> str:
    if market == "TW":
        return effective_market_tw_date_from_iso(iso_str)
    return effective_market_et_date_from_iso(iso_str)


def is_twse_settlement_day(d: date) -> bool:
    """True if Taiwan banks & TWSE clearing process T+2 settlements on `d` (includes post-seal settlement-only days!)."""
    if d.weekday() >= 5:
        return False
    with _CAL_LOCK:
        if d in _OBSERVED_TWSE_CLOSURES:
            return False  # typhoon closure: settlement is postponed too
        dyn_so = _DYNAMIC_TWSE_SETTLEMENT_ONLY.get(d.year)
    if d in (dyn_so if dyn_so is not None else _TWSE_SETTLEMENT_ONLY_DAYS_BY_YEAR.get(d.year, frozenset())):
        return True
    return not is_twse_holiday(d)


def tw_add_settlement_days(d: date, n: int) -> date:
    """Advance `d` by `n` Taiwan stock T+2 settlement business days (TWSE bank settlement calendar)."""
    cur = d
    rem = max(int(n), 0)
    while rem > 0:
        cur += timedelta(days=1)
        if is_twse_settlement_day(cur):
            rem -= 1
    return cur


def tw_equity_fill_settlement_date(
    fill_created_at_iso: str,
    *,
    extra_business_days: int = 0,
    extra_calendar_days: int = 0,
) -> Optional[date]:
    """Compute Taiwan stock T+2 settlement date in Asia/Taipei."""
    if not fill_created_at_iso:
        return None
    try:
        dt = datetime.fromisoformat(fill_created_at_iso)
    except Exception:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    dt_tw = dt.astimezone(TW_TZ)
    trade_d = dt_tw.date()
    while not is_twse_trading_day(trade_d):
        trade_d += timedelta(days=1)
    settle_d = tw_add_settlement_days(trade_d, 2 + max(int(extra_business_days), 0))
    if extra_calendar_days > 0:
        settle_d = settle_d + timedelta(days=int(extra_calendar_days))
    return settle_d


def is_tw_equity_fill_unsettled(
    fill_created_at_iso: str,
    action: str,
    *,
    now_utc: Optional[datetime] = None,
    buy_extra_business_days: int = 0,
    buy_extra_calendar_days: int = 0,
) -> bool:
    """Determine if a Taiwan stock fill is still within its T+2 settlement window (Asia/Taipei)."""
    ref_utc = now_utc or datetime.now(timezone.utc)
    if ref_utc.tzinfo is None:
        ref_utc = ref_utc.replace(tzinfo=timezone.utc)
    now_tw_d = ref_utc.astimezone(TW_TZ).date()
    act = (action or "").upper()
    if act == "BUY":
        settle_d = tw_equity_fill_settlement_date(
            fill_created_at_iso,
            extra_business_days=buy_extra_business_days,
            extra_calendar_days=buy_extra_calendar_days,
        )
        if settle_d is None:
            return True
        return now_tw_d <= settle_d
    settle_d = tw_equity_fill_settlement_date(fill_created_at_iso, extra_business_days=0, extra_calendar_days=0)
    if settle_d is None:
        return False
    return now_tw_d < settle_d


TW_ORDER_ENTRY_OPEN = time(8, 30)


def _next_tw_rth_exec_dt(now_tw: datetime, buffer_minutes: int = 0) -> datetime:
    """Return the next Taiwan execution datetime on a valid TWSE trading day.
    Wave 2 (B7): real ROD limit orders join the 08:30–09:00 pre-open call auction — no post-09:00 buffer."""
    _ = buffer_minutes
    exec_time = TW_ORDER_ENTRY_OPEN
    candidate = now_tw.replace(
        hour=exec_time.hour,
        minute=exec_time.minute,
        second=0,
        microsecond=0,
    )
    if is_twse_trading_day(now_tw.date()) and now_tw < candidate:
        return candidate

    days_ahead = 1
    while True:
        nxt = (now_tw + timedelta(days=days_ahead)).replace(
            hour=exec_time.hour,
            minute=exec_time.minute,
            second=0,
            microsecond=0,
        )
        if is_twse_trading_day(nxt.date()):
            return nxt
        days_ahead += 1


def get_tw_market_session(
    now_utc: Optional[datetime] = None,
    open_buffer_minutes: int = 2,
) -> MarketSessionInfo:
    """Classify the current Taiwan stock (TWSE/TPEx) session.
    Wave 2 (B7): 08:30–09:00 = pre-open call auction where real ROD limit orders are already sent
    (`can_execute_rth_now=True`, `is_preopen_auction=True`); 09:00–13:30 regular session with NO open buffer."""
    _ = open_buffer_minutes  # US only
    buf = 0
    ref_utc = now_utc or datetime.now(timezone.utc)
    if ref_utc.tzinfo is None:
        ref_utc = ref_utc.replace(tzinfo=timezone.utc)

    now_tw = ref_utc.astimezone(TW_TZ)
    now_et = ref_utc.astimezone(ET_TZ)
    today_tw = now_tw.date()
    wd = now_tw.weekday()
    t = now_tw.time()
    rth_open = time(9, 0)
    rth_close = time(13, 30)

    is_rth = False
    is_open_buffer = False
    can_exec = False
    is_digest = False
    closing_auction = False
    preopen = False

    if wd >= 5:
        session: SessionCode = "weekend"
        label = "台股週末休市"
    elif is_twse_holiday(today_tw):
        session = "holiday"
        # An observed unscheduled closure (typhoon day) is not a national holiday
        label = (
            "台股臨時休市（颱風假等，待機補償）"
            if today_tw in observed_twse_closures()
            else "台股國定假日休市（待機補償）"
        )
    elif t < rth_open:
        session = "pre_market"
        is_digest = time(8, 45) <= t < rth_open
        if t >= TW_ORDER_ENTRY_OPEN:
            preopen = True
            can_exec = True
            label = "台股盤前集合競價（08:30–09:00，ROD 限價單直接掛出參與開盤）"
        else:
            label = "台股盤前待機（08:30 起掛出 ROD 限價單）"
    elif rth_open <= t < rth_close:
        is_rth = True
        session = "rth"
        can_exec = True
        label = "台股盤中交易（09:00–13:30，可即時送單）"
        if t >= time(13, 25):
            closing_auction = True
            label = "台股收盤集合競價（13:25–13:30，僅限價 ROD）"
    else:
        session = "after_hours"
        label = "台股已收盤（待機至次一交易日 08:30 掛出 ROD）"

    next_exec_tw = _next_tw_rth_exec_dt(now_tw)
    sec_until = 0 if can_exec else max(int((next_exec_tw - now_tw).total_seconds()), 0)

    if next_exec_tw.date() == today_tw:
        next_tw_str = f"今日 {next_exec_tw.strftime('%H:%M')}"
    elif next_exec_tw.date() == (today_tw + timedelta(days=1)):
        next_tw_str = f"明日 {next_exec_tw.strftime('%H:%M')}"
    else:
        next_tw_str = next_exec_tw.strftime("%m/%d %H:%M")

    eff_tw_date = (
        today_tw.isoformat()
        if (is_twse_trading_day(today_tw) and t >= rth_open)
        else prev_twse_trading_day(today_tw).isoformat()
    )

    return MarketSessionInfo(
        session=session,
        label_zh=label,
        is_rth=is_rth,
        is_open_buffer=is_open_buffer,
        can_execute_rth_now=can_exec,
        is_preopen_digest_window=is_digest,
        is_dst=False,
        rth_hours_tw="09:00–13:30 (台北時間)",
        et_time_str=now_et.strftime("%H:%M ET"),
        tw_time_str=now_tw.strftime("%H:%M TW"),
        next_rth_exec_tw=next_tw_str,
        next_rth_exec_iso=next_exec_tw.astimezone(timezone.utc).isoformat(),
        seconds_until_rth_exec=sec_until,
        open_buffer_minutes=buf,
        et_date_str=today_tw.isoformat(),
        effective_et_date_str=eff_tw_date,
        market="TW",
        is_closing_auction=closing_auction,
        is_preopen_auction=preopen,
    )


def get_market_session(
    market: MarketCode = "US",
    now_utc: Optional[datetime] = None,
    open_buffer_minutes: int = 2,
) -> MarketSessionInfo:
    """Unified session dispatcher for US (NYSE/NASDAQ) and TW (TWSE/TPEx) markets."""
    if market == "TW":
        return get_tw_market_session(now_utc=now_utc, open_buffer_minutes=open_buffer_minutes)
    return get_us_market_session(now_utc=now_utc, open_buffer_minutes=open_buffer_minutes)


def quote_quiet_period_key(market: MarketCode = "US", now_utc: Optional[datetime] = None) -> str:
    """Return a non-empty key identifying the current *price-frozen* window, or `""` when prices may move.

    Price-frozen ("quiet") windows are periods where the final official close is already published and no
    session (regular, auction, after-hours fixed-price or extended) can print a new price:
    - TW: weekends, TWSE holidays, after 14:35 (post fixed-price after-hours session) and before 08:30
      (pre-open auction) on trading days.
    - US: NYSE weekends (Fri 20:00 ET -> Sun 21:00 ET) and NYSE full-day holidays ONLY (SinoPac US extended /
      overnight sessions can still print prices on regular weekday nights, so those are NOT quiet).

    The key is the next RTH execution ISO timestamp, so it stays identical across one whole closed window
    (e.g. Fri 14:35 TW -> Mon 08:30 TW) and changes as soon as a new session can trade. Callers cache the
    confirmed closing quote for the entire window instead of re-polling the broker every few seconds.
    """
    ref_utc = now_utc or datetime.now(timezone.utc)
    if ref_utc.tzinfo is None:
        ref_utc = ref_utc.replace(tzinfo=timezone.utc)
    sess = get_market_session(market, now_utc=ref_utc)
    if market == "TW":
        now_tw = ref_utc.astimezone(TW_TZ)
        t = now_tw.time()
        quiet = sess.session in ("weekend", "holiday") or (
            sess.session == "after_hours" and t >= time(14, 35)
        ) or (sess.session == "pre_market" and t < time(8, 30))
    else:
        quiet = sess.session in ("weekend", "holiday")
    if not quiet:
        return ""
    return f"{market}:{sess.next_rth_exec_iso}"
