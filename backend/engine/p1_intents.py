"""Wave 2 (P1) engine rules, mixed into `StrategyEngine`.

First principles (never violated here):
1. An intent never dies by itself. Only a complete fill, a cancel from GridTrader, or the 30-real-trading-day limit
   of a MANUAL order ends it. Gaps, price bands, closures, the close, a temporary cash shortfall and the T+0 lock
   only make it wait.
2. Price is the floor, time can wait: never buy above the cap / sell below the floor; on a gap the order rests at the
   cap/floor instead of being cancelled.
3. Protective exits are never blocked by buy-side rejects, cooldowns or any brake — only by the exchange limit-down
   price and the T+1 rule.
4. Simple beats clever: one path per market, no velocity brake, no minimum-fee odd-lot splitting.

Contents
- TW resting orders (A5): from 08:30 every valid buy tranche and TP1/TP2 rests as a real ROD limit AT its own price,
  whole lots + odd remainder in one go, when the price is reachable inside today's [limit_down, limit_up].
- Tier 3 single `exiting` state (A2): chase the last real trade down (no attempt / slippage cap), revert to `armed`
  on a rebound, queue at today's limit-down at the next 08:30 if yesterday's exit did not complete.
- T+1 (A3): shares bought today (TW) are never sold today; the locked part waits for the next 08:30.
- Disposition stocks (A4): sells reserve stock first (`reserve_stock`), buys are held (intent kept) until cleared.
- Ex-dividend (A4): pure cash dividend -> every bot price scaled by reference / previous close; anything that changes
  the share count -> bot paused for confirmation.
- Manual intents (A1/A9/A11): unfilled manual orders roll to the next real trading day, up to 30 days.
"""

from __future__ import annotations

import json
import logging
import time as _time
from datetime import date, datetime, time, timedelta, timezone
from typing import Any, Literal, Optional

from ..brokers.base import DispositionInfo
from ..database import utc_now_iso
from ..models import BotConfig, OrderRecord, QueuedCompensationOrder, Quote, TakeProfitTierState
from .calculator import is_tw_etf, round_tw_price, split_tw_common_odd, tw_tick_size
from .spot_receipt import schedule_tw_comp, tw_comp_open_time, tw_scheduled_open
from .corporate_actions import classify_corporate_action, fetch_tw_ex_rights_schedule
from .market_hours import (
    ET_TZ,
    TW_TZ,
    MarketSessionInfo,
    is_nyse_trading_day,
    is_twse_trading_day,
    observed_twse_closures,
    prev_twse_trading_day,
    target_trading_date_for_session,
)

logger = logging.getLogger(__name__)

MANUAL_INTENT_MAX_DAYS = 30
EXIT_SLIP_PCT = 0.5
EXIT_REPRICE_COOLDOWN_SEC = 45.0
TW_PROTECT_BUY_PCT = 1.5
TW_PROTECT_SELL_PCT = 1.0
MKT_OPEN_SLIP_LADDER_PCT: tuple[float, ...] = (0.25, 0.5, 1.0, 1.5, 2.0)
MKT_OPEN_REPRICE_COOLDOWN_SEC = 30.0
MKT_OPEN_MAX_REPRICES = 4
MKT_OPEN_ANTI_SPIKE_PCT = 5.0
MKT_OPEN_BOOK_MAX_AGE_SEC = 30.0
MKT_OPEN_BOOK_MAX_DEV_PCT = 3.0
UNCLEAR_ORDER_STATUSES = ("pending_submit", "unknown", "needs_review", "cancel_pending")
DISP_RESERVED_KV = "disposition_reserved_today"
CORP_CHECKED_KV = "tw_corporate_action_checked"
# The broker's `yd_quantity` (held since yesterday) is only meaningful once its books rolled for the day
TW_YD_FETCH_FROM = time(8, 0)
# 13:30 closing call auction result is in by 13:35; earlier "after-hours" quotes may still be the 13:25 print
TW_CLOSE_RECORD_FROM = time(13, 35)
TW_CLOSE_ACCEPT_ANY_FROM = time(14, 30)
# A reference ABOVE the previous close, or more than 20% below it, can never be a pure cash dividend
CORP_CASH_DIV_MIN_RATIO = 0.80


class P1IntentsMixin:
    # ------------------------------------------------------------------ state

    def _init_p1_state(self) -> None:
        self._tw_yd_cache: dict[str, Any] = {"date": "", "map": None, "mono": -1e9, "refetch_mono": -1e9}
        self._disp_notify_last: dict[str, float] = {}
        self._tw_close_recorded: dict[str, tuple[str, float]] = {}
        self._ex_rights_cache: dict[str, Any] = {"date": "", "data": None}
        # Overridable (tests): free TWSE (listed) + TPEx (OTC) ex-right / ex-dividend schedule fetcher (merged)
        self._ex_rights_fetcher = fetch_tw_ex_rights_schedule

    # ------------------------------------------------------------------ dates

    def _tw_today(self) -> str:
        """Today's TW trading-session date (the engine's own session clock, so every rule agrees on "today")."""
        try:
            d = (self.get_market_session().et_date_str or "").strip()  # type: ignore[attr-defined]
            if d:
                return d[:10]
        except Exception:
            pass
        return self._now_utc().astimezone(TW_TZ).date().isoformat()  # type: ignore[attr-defined]

    def _market_tz(self):
        return TW_TZ if self.market == "TW" else ET_TZ  # type: ignore[attr-defined]

    def _is_real_trading_day(self, d: date) -> bool:
        if self.market == "TW":  # type: ignore[attr-defined]
            return is_twse_trading_day(d) and d not in observed_twse_closures()
        return is_nyse_trading_day(d)

    def _next_real_trading_date(self, after: date) -> date:
        d = after + timedelta(days=1)
        while not self._is_real_trading_day(d):
            d += timedelta(days=1)
        return d

    def _count_trading_days(self, start_iso: str, end_iso_exclusive: str) -> int:
        """Real trading days d with start <= d < end."""
        try:
            d = date.fromisoformat(start_iso[:10])
            end = date.fromisoformat(end_iso_exclusive[:10])
        except ValueError:
            return 0
        n = 0
        while d < end and n < 400:
            if self._is_real_trading_day(d):
                n += 1
            d += timedelta(days=1)
        return n

    # ------------------------------------------------------------------ T+1 (A3)

    def _t0_buy_rows(self) -> list[dict[str, Any]]:
        """BUY fill chunks whose exchange trade date (the order's session date) is today (TW only)."""
        if self.market != "TW":  # type: ignore[attr-defined]
            return []
        today = self._tw_today()
        start = self._now_utc().astimezone(TW_TZ).replace(hour=0, minute=0, second=0, microsecond=0)  # type: ignore[attr-defined]
        since = (start - timedelta(days=4)).astimezone(timezone.utc).isoformat()
        out: list[dict[str, Any]] = []
        try:
            rows = self.db.list_fills_since(since, action="BUY")  # type: ignore[attr-defined]
        except Exception:
            logger.exception("T+0 lock lookup failed")
            return []
        for r in rows:
            sess_d = str(r.get("session_date") or "")
            if not sess_d:
                try:
                    sess_d = datetime.fromisoformat(r["created_at"]).astimezone(TW_TZ).date().isoformat()
                except Exception:
                    sess_d = today
            if sess_d == today:
                out.append(r)
        return out

    def _manual_transfer_locks(self) -> dict[str, int]:
        raw = self.db.get_kv("manual_t0_transferred_locks")
        if not raw:
            return {}
        data = json.loads(raw)
        return data["by_symbol"] if data["date"] == self._tw_today() else {}

    def _t0_locked(
        self,
        *,
        bot_id: Optional[str] = None,
        symbol: Optional[str] = None,
        manual: bool = False,
        custom_etf_id: Optional[str] = None,
    ) -> int:
        """Shares bought today (TW) for one owner: a bot (optionally one constituent), manual spot, or a Custom ETF."""
        if self.market != "TW":  # type: ignore[attr-defined]
            return 0
        sym_u = (symbol or "").upper()
        total = 0
        for r in self._t0_buy_rows():
            if sym_u and r["symbol"] != sym_u:
                continue
            lt = r.get("leg_type")
            if bot_id is not None:
                if r.get("bot_id") != bot_id or lt == "custom_etf":
                    continue
            elif custom_etf_id is not None:
                if lt != "custom_etf" or r.get("bot_id") != custom_etf_id:
                    continue
            elif manual:
                if not (lt == "spot" or (not r.get("bot_id") and lt != "custom_etf")):
                    continue
            total += int(r["qty"])
        if manual:
            locks = self._manual_transfer_locks()
            total += locks.get(sym_u, 0) if sym_u else sum(locks.values())
        return total

    def _tw_yd_map(self, *, force: bool = False) -> Optional[dict[str, Optional[int]]]:
        """Broker `yd_quantity` per symbol (None = unknown -> no extra cap, the exact local T+0 lock decides).

        Red-team P1-6: only fetched from 08:00 Taipei — before the broker rolls its books, yesterday's figure would
        cap today's sells (a cache taken at 23:00 used to lock every take-profit until the next refresh). A symbol
        the broker reports without `yd_quantity` stays unknown (None), never 0."""
        if self.market != "TW" or self._is_paper_broker():  # type: ignore[attr-defined]
            return None
        if self._now_utc().astimezone(TW_TZ).time() < TW_YD_FETCH_FROM:  # type: ignore[attr-defined]
            return None
        today = self._tw_today()
        c = self._tw_yd_cache
        now_m = self._mono()  # type: ignore[attr-defined]
        if not force:
            if c["date"] == today and c["map"] is not None:
                return c["map"]
            if c["date"] == today and now_m - float(c["mono"]) < 600.0:
                return None
        c["date"], c["mono"], c["map"] = today, now_m, None
        try:
            positions = self.broker.list_positions()  # type: ignore[attr-defined]
        except Exception:
            positions = None
        if not positions:
            return None
        if not any(getattr(p, "yd_quantity", None) is not None for p in positions):
            return None
        c["map"] = {
            str(p.symbol).upper(): (None if getattr(p, "yd_quantity", None) is None else int(p.yd_quantity))
            for p in positions
        }
        c["qty"] = {str(p.symbol).upper(): int(getattr(p, "quantity", 0) or 0) for p in positions}
        return c["map"]

    def _odd_lot_yd_truncation_suspect(self, symbol: str, local_free: int) -> bool:
        """Red-team P2-6: a pure odd-lot holding (0 < broker qty < 1000) reported with yd = 0 may be `Unit.Share`
        truncation (yd still counted in lots -> 0). When our own books say the shares are free and NOTHING of this
        symbol was bought today, yd = 0 cannot be a real T+0 lock -> never let it block the protective exit."""
        sym_u = symbol.upper()
        yd = (self._tw_yd_cache.get("map") or {}).get(sym_u)
        qty = int((self._tw_yd_cache.get("qty") or {}).get(sym_u, 0) or 0)
        if yd != 0 or not (0 < qty < 1000) or local_free <= 0:
            return False
        return self._t0_locked(symbol=sym_u) == 0

    def _tw_symbol_committed_sells(self, symbol: str) -> int:
        """Today's SELL fills + unfilled working SELL orders for `symbol` across every owner."""
        sym_u = symbol.upper()
        today = self._tw_today()
        committed = 0
        for o in self.db.list_reserved_orders():  # type: ignore[attr-defined]
            if o.symbol.upper() == sym_u and o.action == "SELL":
                committed += max(int(o.quantity) - int(o.filled_quantity or 0), 0)
        start = self._now_utc().astimezone(TW_TZ).replace(hour=0, minute=0, second=0, microsecond=0)  # type: ignore[attr-defined]
        try:
            for r in self.db.list_fills_since(start.astimezone(timezone.utc).isoformat(), action="SELL"):  # type: ignore[attr-defined]
                if r["symbol"] == sym_u:
                    committed += int(r["qty"])
        except Exception:
            pass
        _ = today
        return committed

    def _tw_broker_sell_cap(self, symbol: str) -> Optional[int]:
        """Cross-check with the broker: yesterday's shares minus everything already sold / working today.
        None when the broker did not report a `yd_quantity` for this symbol (unknown is never treated as 0)."""
        yd = self._tw_yd_map()
        if yd is None:
            return None
        held_yd = yd.get(symbol.upper())
        if held_yd is None:
            return None
        return max(int(held_yd) - self._tw_symbol_committed_sells(symbol), 0)

    def _t1_cap(self, local_free: int, symbol: str) -> int:
        if self.market != "TW":  # type: ignore[attr-defined]
            return max(local_free, 0)
        cap = self._tw_broker_sell_cap(symbol)
        if cap is not None and cap < local_free:
            # A broker cap below what our own books say is sellable may be a stale cache: re-verify once (60 s
            # throttle) before it ever blocks a take-profit / protective exit.
            now_m = self._mono()  # type: ignore[attr-defined]
            if now_m - float(self._tw_yd_cache.get("refetch_mono", -1e9)) >= 60.0:
                self._tw_yd_cache["refetch_mono"] = now_m
                self._tw_yd_map(force=True)
                cap = self._tw_broker_sell_cap(symbol)
        if cap == 0 and self._odd_lot_yd_truncation_suspect(symbol, local_free):
            logger.warning(
                "TW %s: broker yd_quantity=0 on a pure odd-lot holding with no buy today looks like Unit.Share "
                "truncation; using the local free shares (%d) for the protective exit", symbol, local_free,
            )
            cap = None
        return max(min(local_free, cap) if cap is not None else local_free, 0)

    # ------------------------------------------------------------------ disposition (A4)

    def _disposition(self, symbol: str) -> Optional[DispositionInfo]:
        if self.market != "TW":  # type: ignore[attr-defined]
            return None
        fn = getattr(self.broker, "get_disposition_info", None)  # type: ignore[attr-defined]
        if not callable(fn):
            return None
        try:
            info = fn(symbol)
        except Exception:
            return None
        return info if (info is not None and getattr(info, "active", False)) else None

    def _disposition_blocks_buy(self, symbol: str, quantity: int) -> bool:
        info = self._disposition(symbol)
        return bool(info is not None and info.level > 0 and info.needs_prepay(max(int(quantity), 1)))

    def _exit_reprice_cooldown_sec(self, symbol: str) -> float:
        info = self._disposition(symbol)
        if info is not None and info.match_interval_min > 0:
            return float(info.match_interval_min) * 60.0
        return EXIT_REPRICE_COOLDOWN_SEC

    def _load_disp_reserved(self) -> dict[str, int]:
        try:
            raw = self.db.get_kv(DISP_RESERVED_KV)  # type: ignore[attr-defined]
            rec = json.loads(raw) if raw else {}
        except Exception:
            rec = {}
        if rec.get("date") != self._tw_today():
            return {}
        return {str(k): int(v) for k, v in (rec.get("symbols") or {}).items()}

    def _save_disp_reserved(self, m: dict[str, int]) -> None:
        try:
            self.db.set_kv(DISP_RESERVED_KV, json.dumps({"date": self._tw_today(), "symbols": m}))  # type: ignore[attr-defined]
        except Exception:
            logger.exception("Failed persisting disposition reservations")

    def _ensure_disposition_sell_reserve(self, symbol: str, quantity: int) -> tuple[bool, str]:
        """Before a TW SELL of a disposition stock that needs prepayment: reserve (圈券) exactly what is still missing
        today (`reserve_stock`). Never touches cash (`reserve_earmarking` is never called)."""
        info = self._disposition(symbol)
        if info is None or not info.needs_prepay(quantity):
            return True, ""
        sym_u = symbol.upper()
        reserved = self._load_disp_reserved()
        have = int(reserved.get(sym_u, 0))
        need = self._tw_symbol_committed_sells(sym_u) + int(quantity) - have
        if need <= 0:
            return True, ""
        try:
            ok, msg = self.broker.reserve_stock(sym_u, need)  # type: ignore[attr-defined]
        except Exception as exc:
            ok, msg = False, str(exc)
        if not ok:
            return False, msg or "處置股預收券失敗"
        reserved[sym_u] = have + need
        self._save_disp_reserved(reserved)
        return True, msg or f"處置股已預收券 {need:,} 股"

    def _emit_disposition_event(self, key: str, ev: dict[str, Any], throttle_sec: float = 900.0) -> Optional[dict[str, Any]]:
        now_m = self._mono()  # type: ignore[attr-defined]
        last = self._disp_notify_last.get(key)
        if last is not None and now_m - last < throttle_sec:
            return None
        self._disp_notify_last[key] = now_m
        self._emit(ev["event"], ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    def _sync_bot_disposition_hold(self, bot: BotConfig, blocked: bool) -> Optional[dict[str, Any]]:
        """Notify once when a bot's buys are held for a disposition stock, and once when they resume."""
        if blocked == bool(bot.disposition_buy_hold):
            return None
        bot.disposition_buy_hold = blocked
        self.db.save_bot(bot)  # type: ignore[attr-defined]
        info = self._disposition(bot.symbol)
        lvl = f"（第 {info.level} 級處置，撮合間隔 {info.match_interval_min} 分）" if info else ""
        ev = {
            "event": "disposition_buy_hold" if blocked else "disposition_buy_resumed",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": bot.symbol,
            "reason": (
                f"{bot.symbol} 進入處置{lvl}需預收款，已暫停買進（買進意圖完整保留、停利與移動停利照常），解除處置後自動恢復"
                if blocked
                else f"{bot.symbol} 已解除處置／不需預收款，自動恢復買進"
            ),
        }
        self._emit(ev["event"], ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    # ------------------------------------------------------------------ TW band (A5)

    def _tw_resting_price(self, symbol: str, price: float, action: Literal["BUY", "SELL"]) -> Optional[float]:
        """Reachable resting price inside today's band (None = not reachable today -> do not send, wait).
        BUY above limit-up rests at limit-up (still never above its cap); BUY below limit-down cannot fill today.
        SELL below limit-down rests at limit-down (still never below its floor); SELL above limit-up cannot fill."""
        px = round_tw_price(price, symbol, "down" if action == "BUY" else "up")
        ld, lu = self._get_tw_price_limits(symbol)  # type: ignore[attr-defined]
        if not (ld and lu):
            # Live accounts never send without a verified daily band; paper has no band concept
            return px if self._is_paper_broker() else None  # type: ignore[attr-defined]
        if action == "BUY":
            if px < ld - 1e-9:
                return None
            return round_tw_price(min(px, lu), symbol, "down")
        if px > lu + 1e-9:
            return None
        return round_tw_price(max(px, ld), symbol, "up")

    # ------------------------------------------------------------------ orders helpers

    def _open_tier_sell_orders(self, bot: BotConfig, tier_index: int) -> list[OrderRecord]:
        return [
            o
            for o in self.db.list_reserved_orders()  # type: ignore[attr-defined]
            if o.bot_id == bot.id
            and o.action == "SELL"
            and o.leg_type == "tp_tier"
            and o.leg_index == tier_index
            and (o.cycle_count is None or o.cycle_count == bot.cycle_count)
        ]

    def _remaining_tier_shares(self, bot: BotConfig, tier: TakeProfitTierState, exclude_order_id: Optional[str] = None) -> int:
        open_unfilled = sum(
            max(int(o.quantity) - int(o.filled_quantity or 0), 0)
            for o in self._open_tier_sell_orders(bot, tier.tier)
            if o.id != exclude_order_id
        )
        return max(int(tier.planned_shares) - int(tier.filled_shares) - open_unfilled, 0)

    def _tw_legs(self, qty: int, *, allow_odd: bool) -> list[int]:
        if self.market != "TW":  # type: ignore[attr-defined]
            return [int(qty)] if qty > 0 else []
        return [q for q, lot in split_tw_common_odd(qty) if allow_odd or lot == "Common"]

    @staticmethod
    def _stop_line(bot: BotConfig) -> float:
        return round(bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2)

    def _exit_common_price(self, symbol: str, last_price: float) -> float:
        raw = float(last_price) * (1.0 - EXIT_SLIP_PCT / 100.0)
        if self.market == "TW":  # type: ignore[attr-defined]
            ld, _lu = self._get_tw_price_limits(symbol)  # type: ignore[attr-defined]
            if ld and ld > 0:
                raw = max(raw, float(ld))
        return self._round_market_price(raw, symbol, "down", clamp_limits=True, clamp_action="SELL")  # type: ignore[attr-defined]

    def _immediate_cap(self, bot: BotConfig, tr: Any, quote: Optional[Quote], session: MarketSessionInfo) -> float:
        """立即進場第 1 批: today's cap = reference x (1 + cap%). Day 1 reference = the creation price; every later trading
        day it is re-based on that day's previous close (TW contract reference / quote prev_close)."""
        pct = float(tr.immediate_cap_pct or self.db.get_settings().max_buy_gap_chase_pct)  # type: ignore[attr-defined]
        today = target_trading_date_for_session(session, self.market) or session.et_date_str  # type: ignore[attr-defined]
        ref = 0.0
        if tr.immediate_anchor_date and tr.immediate_anchor_date == today and tr.immediate_anchor_price:
            ref = float(tr.immediate_anchor_price)
        if ref <= 0:
            try:
                ref = float(self.broker.get_reference_price(bot.symbol) or 0.0)  # type: ignore[attr-defined]
            except Exception:
                ref = 0.0
        if ref <= 0 and quote is not None:
            ref = float(quote.prev_close or 0.0) or float(quote.price or 0.0)
        if ref <= 0:
            ref = float(tr.immediate_anchor_price or tr.trigger_price or 0.0)
        return self._round_market_price(ref * (1.0 + pct / 100.0), bot.symbol, "down", clamp_limits=False)  # type: ignore[attr-defined]

    # ------------------------------------------------------------------ TW resting orders (A5)

    def _place_tw_resting_orders(
        self, bot: BotConfig, session: MarketSessionInfo, *, exit_only: bool = False
    ) -> list[dict[str, Any]]:
        """Taiwan: from 08:30 keep a real ROD limit resting at every valid buy tranche / TP1 / TP2 price."""
        events: list[dict[str, Any]] = []
        if self.market != "TW" or bot.custom_etf_id or self._must_queue_for_rth(session):  # type: ignore[attr-defined]
            return events
        if self.is_kill_switch_active():  # type: ignore[attr-defined]
            return events
        if not exit_only:
            events.extend(self._place_tw_resting_buys(bot, session))
            bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
        events.extend(self._place_tw_resting_tps(bot, session))
        bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
        if getattr(session, "is_preopen_auction", False):
            events.extend(self._tw_preopen_exit_carryover(bot, session))
        return events

    @staticmethod
    def _bot_exit_active(bot: BotConfig) -> bool:
        """Tier 3 protective exit in progress (`exiting`): the bot is selling everything, it never buys meanwhile."""
        if len(bot.tp_tiers) >= 3 and bot.tp_tiers[2].exit_active and bot.tp_tiers[2].status != "filled":
            return True
        if bot.custom_etf_id and len(bot.tp_tiers) >= 3 and bot.tp_tiers[2].tier == 3:
            if getattr(bot.tp_tiers[2], "etf_fired_date", None) and bot.tp_tiers[2].status != "filled":
                return True
        return False

    def _cancel_bot_buys_for_exit(self, bot: BotConfig, reason: str) -> list[dict[str, Any]]:
        """Red-team P1-1: entering `exiting` pulls every working BUY of this bot (resting TW ROD tranche orders, US
        staged buys, one-tap manual bot buys) so a late buy fill can never land inside a liquidation."""
        events: list[dict[str, Any]] = []
        if any(tr.status == "staged" for tr in bot.tranches):
            events.extend(self._withdraw_bot_staged_orders(bot, reason, side="BUY"))  # type: ignore[attr-defined]
        for o in self.db.list_open_orders():  # type: ignore[attr-defined]
            if o.bot_id != bot.id or o.action != "BUY" or o.status not in ("submitted", "partially_filled"):
                continue
            if not o.broker_order_id or (o.cycle_count is not None and o.cycle_count != bot.cycle_count):
                continue
            events.extend(self._request_cancel_order(o, reason)[3])  # type: ignore[attr-defined]
        return events

    def _place_tw_resting_buys(self, bot: BotConfig, session: MarketSessionInfo) -> list[dict[str, Any]]:
        events: list[dict[str, Any]] = []
        if bot.is_paused or bot.status == "paused" or bot.buy_paused or not bot.tranches:
            return events
        if self._bot_exit_active(bot):
            return events  # red-team P1-1: never rest new buys while the protective exit is liquidating
        if self._bot_in_reject_backoff(bot):  # type: ignore[attr-defined]
            return events
        need_qty = max((t.planned_shares for t in bot.tranches if t.status in ("waiting", "submitted")), default=0)
        blocked = self._disposition_blocks_buy(bot.symbol, need_qty) if need_qty > 0 else False
        hold_ev = self._sync_bot_disposition_hold(bot, blocked)
        if hold_ev:
            events.append(hold_ev)
        if blocked:
            return events
        t1 = bot.tranches[0]
        t1_locked = t1.status == "filled" or (t1.filled_shares > 0 and bool(bot.t1_anchor_price))
        quote: Optional[Quote] = None
        for idx, tr in enumerate(bot.tranches):
            if bot.anchor_mode == "deep_dip" and idx > 0 and not t1_locked:
                break
            if tr.status not in ("waiting", "submitted") or tr.planned_shares <= 0:
                continue
            if self._is_leg_on_user_hold(tr, session):  # type: ignore[attr-defined]
                continue
            if self.db.has_queued_compensation_for_leg(bot.id, "BUY", "tranche", tr.index):  # type: ignore[attr-defined]
                continue
            sibs = self._open_buy_orders_for_tranche(bot.id, tr.index, bot.cycle_count)  # type: ignore[attr-defined]
            if any(o.status in UNCLEAR_ORDER_STATUSES for o in sibs):
                continue
            unplaced = self._remaining_tranche_shares(bot, tr)  # type: ignore[attr-defined]
            if unplaced <= 0:
                continue
            if tr.immediate_cap_pct:
                if quote is None:
                    try:
                        quote = self.broker.get_quote(bot.symbol)  # type: ignore[attr-defined]
                    except Exception:
                        quote = None
                target = self._immediate_cap(bot, tr, quote, session)
                lbl = f"立即進場第 {tr.index} 批（當日上限 {self._cur()}{target:,.2f}）"  # type: ignore[attr-defined]
            else:
                target = float(tr.trigger_price)
                lbl = f"第 {tr.index} 批買點 {self._cur()}{target:,.2f}"  # type: ignore[attr-defined]
            px = self._tw_resting_price(bot.symbol, target, "BUY")
            if px is None:
                continue  # below today's limit-down (unreachable) or no verified band: wait for a later day
            res = self._execute_buy_all_legs(  # type: ignore[attr-defined]
                bot, tr, unplaced, px, f"台股 ROD 掛單：{lbl}（08:30 起直接掛出，未成交每日續掛）",
                resting=True, allow_odd=True,  # 2026/12/07 起零股與整股同為 08:30 起可委託：一次送齊
            )
            if res:
                events.append(res)
            bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
            if res and res.get("event") in ("order_unknown", "buy_blocked_insufficient_cash", "blocked_kill_switch"):
                break
        return events

    def _place_tw_resting_tps(self, bot: BotConfig, session: MarketSessionInfo) -> list[dict[str, Any]]:
        events: list[dict[str, Any]] = []
        if bot.strategy_type != "wide_grid" or bot.total_shares <= 0 or bot.avg_cost <= 0 or len(bot.tp_tiers) < 3:
            return events
        if (bot.is_paused or bot.status == "paused") and not self._is_exit_only_cooldown(bot):  # type: ignore[attr-defined]
            return events
        if self._bot_in_sell_reject_backoff(bot):  # type: ignore[attr-defined]
            return events
        in_auction = bool(getattr(session, "is_closing_auction", False))
        for tier_idx in (1, 2):
            bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
            tier = bot.tp_tiers[tier_idx - 1]
            if tier.status not in ("waiting", "submitted") or tier.planned_shares <= 0 or not tier.target_price:
                continue
            if self._is_leg_on_user_hold(tier, session):  # type: ignore[attr-defined]
                continue
            if self.db.has_queued_compensation_for_leg(bot.id, "SELL", "tp_tier", tier.tier):  # type: ignore[attr-defined]
                continue
            working = self._open_tier_sell_orders(bot, tier.tier)
            if any(o.status in UNCLEAR_ORDER_STATUSES for o in working):
                continue
            px = self._tw_resting_price(bot.symbol, float(tier.target_price), "SELL")
            if px is None:
                continue  # above today's limit-up: cannot fill today, wait
            if working:
                tick = tw_tick_size(px, is_tw_etf(bot.symbol))
                if not in_auction and any(abs(float(o.limit_price) - px) >= tick / 2.0 for o in working):
                    # Average cost moved (another tranche filled): re-sync the resting TP to the new target
                    for o in working:
                        events.extend(self._request_cancel_order(o, f"停利目標更新為 {self._cur()}{px:,.2f}，撤舊單重掛")[3])  # type: ignore[attr-defined]
                    continue
            unplaced = self._remaining_tier_shares(bot, tier)
            qty = min(unplaced, self._get_free_bot_sell_shares(bot))  # type: ignore[attr-defined]
            if qty <= 0:
                continue  # nothing sellable now (T+1 lock / all already working): the rest waits for 08:30
            res = self._execute_sell_all_legs(  # type: ignore[attr-defined]
                bot, tier, qty, px,
                f"台股 ROD 停利掛單：第 {tier.tier} 階目標 {self._cur()}{px:,.2f}（未成交每日續掛，不低於目標價）",  # type: ignore[attr-defined]
                None, resting=True, allow_odd=True,  # 2026/12/07 起零股 08:30 即可委託，整零一次送齊
            )
            if res:
                events.append(res)
        return events

    def _tw_preopen_exit_carryover(self, bot: BotConfig, session: MarketSessionInfo) -> list[dict[str, Any]]:
        """Yesterday's protective exit did not complete (e.g. locked limit-down): at 08:30 queue ALL remaining shares
        (whole lots AND odd lots — TWSE intraday odd-lot orders are accepted from 08:30 since 2026/12/07) at today's
        limit-down price so both join the 09:00 opening match."""
        events: list[dict[str, Any]] = []
        if len(bot.tp_tiers) < 3 or bot.total_shares <= 0:
            return events
        t3 = bot.tp_tiers[2]
        if not (t3.exit_active and t3.status == "exiting"):
            return events
        if self._bot_in_sell_reject_backoff(bot) or self._is_leg_on_user_hold(t3, session):  # type: ignore[attr-defined]
            return events
        working = self._open_tier_sell_orders(bot, 3)
        if any(o.status in UNCLEAR_ORDER_STATUSES for o in working):
            return events
        ld, _lu = self._get_tw_price_limits(bot.symbol)  # type: ignore[attr-defined]
        if not ld or ld <= 0:
            return events
        # Red-team P2-12: today's reference (previous close) already back ABOVE the stop line -> do not dump the
        # position at limit-down blindly; the 09:00 real opening print decides between holding (revert) and exiting.
        try:
            ref_today = float(self.broker.get_reference_price(bot.symbol) or 0.0)  # type: ignore[attr-defined]
        except Exception:
            ref_today = 0.0
        if ref_today > 0 and ref_today > self._stop_line(bot) + 1e-9:
            return events
        unplaced = self._remaining_tier_shares(bot, t3)
        qty = min(unplaced, self._get_free_bot_sell_shares(bot))  # type: ignore[attr-defined]
        if qty <= 0:
            return events
        px = round_tw_price(float(ld), bot.symbol, "up")
        res = self._execute_sell_all_legs(  # type: ignore[attr-defined]
            bot, t3, qty, px, f"移動停利出場中：前日未出清，08:30 以今日跌停價 {self._cur()}{px:,.2f} 排隊開盤集合競價",  # type: ignore[attr-defined]
            None, allow_odd=True,
        )
        if res:
            events.append(res)
        return events

    # ------------------------------------------------------------------ Tier 3 `exiting` (A2)

    @staticmethod
    def _cancel_retry_not_due(o: OrderRecord, now_dt: datetime) -> bool:
        raw = (o.next_cancel_retry_at or "").strip()
        if not raw:
            return False
        try:
            due = datetime.fromisoformat(raw)
        except ValueError:
            return False
        return (due if due.tzinfo else due.replace(tzinfo=timezone.utc)) > now_dt

    def _drive_trailing_exit(
        self, bot: BotConfig, quote: Quote, session: MarketSessionInfo, eval_price: float, *, rth_ready: bool
    ) -> list[dict[str, Any]]:
        """Single protective-exit state machine for ordinary bots (both markets)."""
        events: list[dict[str, Any]] = []
        if bot.strategy_type != "wide_grid" or len(bot.tp_tiers) < 3 or bot.total_shares <= 0 or not bot.trailing_armed:
            return events
        t3 = bot.tp_tiers[2]
        if t3.status in ("submitted", "cancel_pending") and not t3.exit_active:
            # Legacy rows from the removed reprice machine: an exit order is working -> it IS the exiting state
            t3.exit_active, t3.status = True, "exiting"
            t3.reprice_attempts = max(int(t3.reprice_attempts or 0), 1)
            self.db.save_bot(bot)  # type: ignore[attr-defined]
        if t3.status in ("unknown", "filled") or t3.planned_shares <= 0:
            return events
        stop_line = self._stop_line(bot)
        t3.target_price = stop_line
        cur = self._cur()  # type: ignore[attr-defined]
        if not t3.exit_active:
            if t3.status != "armed" or self._is_leg_on_user_hold(t3, session) or eval_price > stop_line:  # type: ignore[attr-defined]
                return events
            t3.exit_active = True
            t3.status = "exiting"
            t3.reprice_anchor_price = stop_line
            t3.reprice_attempts = 0
            t3.reprice_cooldown_until = None
            t3.pending_reprice = False
            self.db.save_bot(bot)  # type: ignore[attr-defined]
            ev = {
                "event": "trailing_exit_started",
                "bot_id": bot.id,
                "bot_name": bot.name,
                "symbol": bot.symbol,
                "reason": (
                    f"移動停利觸發（波段高點 {cur}{bot.trailing_high_price:,.2f} 回跌 -{bot.trailing_stop_pct:g}% 至 {cur}{stop_line:,.2f}，"
                    f"最新成交 {cur}{eval_price:,.2f}），進入「出場中」：每讓 {EXIT_SLIP_PCT:g}% 追賣到出清為止，站回停利線自動撤回續抱"
                ),
            }
            events.append(ev)
            self._emit("trailing_exit_started", ev)  # type: ignore[attr-defined]
            self._push_notifications([ev])  # type: ignore[attr-defined]
            events.extend(self._cancel_bot_buys_for_exit(bot, "移動停利出場中：撤銷尚未成交的買單（出場期間不加碼）"))
            bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
            if len(bot.tp_tiers) < 3 or bot.total_shares <= 0:
                return events
            t3 = bot.tp_tiers[2]
            t3.target_price = stop_line

        working = self._open_tier_sell_orders(bot, 3)
        if eval_price > stop_line:
            # Rebound above the stop line: pull the exit orders and go back to `armed` (keep holding)
            all_gone = True
            now_dt = datetime.now(timezone.utc)
            for o in working:
                if o.status == "cancel_pending" and self._cancel_retry_not_due(o, now_dt):
                    all_gone = False  # red-team P2-7: a cancel is already in flight -> never re-hit the API every tick
                    continue
                confirmed, _pending, _failed, c_evs = self._request_cancel_order(  # type: ignore[attr-defined]
                    o, f"價格 {cur}{eval_price:,.2f} 站回移動停利線 {cur}{stop_line:,.2f}，撤銷出場單回到續抱"
                )
                events.extend(c_evs)
                all_gone = all_gone and confirmed
            bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
            if len(bot.tp_tiers) < 3 or bot.total_shares <= 0:
                return events
            t3 = bot.tp_tiers[2]
            if all_gone and not self._open_tier_sell_orders(bot, 3) and t3.status != "filled":
                t3.exit_active = False
                t3.status = "armed"
                t3.staged_order_id = None
                t3.staged_at = None
                t3.reprice_anchor_price = None
                t3.reprice_cooldown_until = None
                self.db.save_bot(bot)  # type: ignore[attr-defined]
                ev = {
                    "event": "trailing_exit_reverted",
                    "bot_id": bot.id,
                    "bot_name": bot.name,
                    "symbol": bot.symbol,
                    "reason": f"價格 {cur}{eval_price:,.2f} 站回移動停利線 {cur}{stop_line:,.2f} 之上，已撤回出場單並回到「已武裝」續抱追蹤",
                }
                events.append(ev)
                self._emit("trailing_exit_reverted", ev)  # type: ignore[attr-defined]
            return events

        if not rth_ready or self.is_kill_switch_active() or self._bot_in_sell_reject_backoff(bot):  # type: ignore[attr-defined]
            return events
        if self._is_leg_on_user_hold(t3, session):  # type: ignore[attr-defined]
            return events
        if any(o.status in UNCLEAR_ORDER_STATUSES for o in working):
            return events  # incl. `cancel_pending`: the sync loop retries on its own backoff (never every tick)
        desired = self._exit_common_price(bot.symbol, eval_price)
        if working:
            if getattr(session, "is_closing_auction", False):
                return events  # 13:25–13:30: never churn cancel/replace in the closing call auction
            lowest = min(float(o.limit_price) for o in working)
            if not eval_price < lowest - 1e-9:
                return events  # no new real trade below our price: nothing to chase
            cd_until = t3.reprice_cooldown_until
            if cd_until:
                try:
                    cd_dt = datetime.fromisoformat(cd_until)
                    if (cd_dt if cd_dt.tzinfo else cd_dt.replace(tzinfo=timezone.utc)) > datetime.now(timezone.utc):
                        return events
                except ValueError:
                    pass
            all_gone = True
            chase_now = datetime.now(timezone.utc)
            for o in working:
                if o.status == "cancel_pending" and self._cancel_retry_not_due(o, chase_now):
                    all_gone = False  # red-team P2-5: cancel already in flight -> never re-hit the API every tick
                    continue
                confirmed, _p, _f, c_evs = self._request_cancel_order(  # type: ignore[attr-defined]
                    o, f"出場中：最新成交 {cur}{eval_price:,.2f} 跌破出場限價 {cur}{float(o.limit_price):,.2f}，撤單追價重掛"
                )
                events.extend(c_evs)
                all_gone = all_gone and confirmed
            bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
            if not all_gone or len(bot.tp_tiers) < 3 or bot.total_shares <= 0:
                return events
            t3 = bot.tp_tiers[2]
            if t3.status == "filled":
                return events
        unplaced = self._remaining_tier_shares(bot, t3)
        qty = min(unplaced, self._get_free_bot_sell_shares(bot))  # type: ignore[attr-defined]
        if qty <= 0:
            return events  # T+1-locked shares wait for the next 08:30
        attempt = int(t3.reprice_attempts or 0) + 1
        res = self._execute_sell_all_legs(  # type: ignore[attr-defined]
            bot, t3, qty, desired,
            f"移動停利出場中（第 {attempt} 次掛單，最新成交 {cur}{eval_price:,.2f}，限價 {cur}{desired:,.2f}，無次數上限追到出清）",
            quote, allow_odd=True,  # 2026/12/07 起零股 08:30 即可委託：盤前也整零一次送齊
        )
        if res:
            events.append(res)
        if res and res.get("event") in ("order_submitted", "order_filled", "order_partial_filled"):
            bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
            if len(bot.tp_tiers) >= 3:
                t3 = bot.tp_tiers[2]
                t3.reprice_attempts = attempt
                t3.reprice_et_date = session.et_date_str
                t3.reprice_cooldown_until = (
                    datetime.now(timezone.utc) + timedelta(seconds=self._exit_reprice_cooldown_sec(bot.symbol))
                ).isoformat()
                self.db.save_bot(bot)  # type: ignore[attr-defined]
                if attempt > 1:
                    rp = {
                        "event": "trailing_exit_repriced",
                        "bot_id": bot.id,
                        "symbol": bot.symbol,
                        "new_limit": desired,
                        "attempt": attempt,
                        "reason": f"出場中追價第 {attempt} 次：最新成交 {cur}{eval_price:,.2f}，新限價 {cur}{desired:,.2f}",
                    }
                    events.append(rp)
                    self._emit("trailing_exit_repriced", rp)  # type: ignore[attr-defined]
        return events

    # ------------------------------------------------------------------ manual intents (A1/A9/A11)

    def _intent_fields(self, target_date: Optional[str]) -> dict[str, Any]:
        return {
            "intent_days_used": 0,
            "intent_max_days": MANUAL_INTENT_MAX_DAYS,
            "intent_origin_date": target_date,
        }

    def _roll_comp_forward(self, item: QueuedCompensationOrder, session: MarketSessionInfo) -> Optional[dict[str, Any]]:
        """A reservation whose trading date passed without completing is NOT dropped: it moves to the next real trading
        day (manual intents count real trading days and expire after 30 with a notification)."""
        today = (session.et_date_str or "").strip()
        tgt = (item.target_et_date or "").strip()
        if not today or not tgt:
            return None
        if tgt >= today:
            if self.market == "TW":
                previous = item.scheduled_open_tw
                schedule_tw_comp(item, session)
                if item.scheduled_open_tw != previous:
                    self.db.save_compensation_order(item)
            return None
        passed = self._count_trading_days(tgt, today)
        if item.intent_max_days:
            item.intent_days_used = int(item.intent_days_used or 0) + passed
            if item.intent_days_used >= item.intent_max_days:
                return self._expire_manual_intent(item)
        new_target = target_trading_date_for_session(session, self.market) or today  # type: ignore[attr-defined]
        item.target_et_date = new_target
        if self.market == "TW":
            schedule_tw_comp(item, session)
        else:
            item.scheduled_open_tw = session.next_rth_exec_tw
        item.rested_et_date = None
        item.rested_during_real_rth = False
        self.db.save_compensation_order(item)  # type: ignore[attr-defined]
        return None

    def _expire_manual_intent(self, item: QueuedCompensationOrder) -> dict[str, Any]:
        item.status = "expired_unfilled"
        item.resolution_note = (
            f"手動委託意圖已達 {item.intent_max_days} 個真實交易日有效期上限仍未成交，自動過期（未再送出新委託）"
        )
        item.resolved_at = utc_now_iso()
        self.db.save_compensation_order(item)  # type: ignore[attr-defined]
        ev = {"event": "manual_intent_expired", "item": item.model_dump(), "symbol": item.symbol, "reason": item.resolution_note}
        self._emit("manual_intent_expired", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    def _on_order_session_expired(self, order: OrderRecord) -> Optional[dict[str, Any]]:
        """A manual ROD/DAY limit that is still unfilled at the close rolls to the next real trading day
        (same limit, remaining shares) until filled, cancelled in GridTrader, or 30 real trading days are used."""
        rem = max(int(order.quantity) - int(order.filled_quantity or 0), 0)
        if rem <= 0 or order.order_type != "LMT" or (order.tif or "").upper() not in ("ROD", "DAY"):
            return None
        if order.leg_type not in ("spot", "manual_bot"):
            return None
        if order.user_cancel_requested:
            return None  # red-team P1-11: the user cancelled it in GridTrader -> the intent ends, never rolled
        if order.intent_closure_rolled:
            return None  # red-team P2-1: an observed closure already re-queued this intent (never twice)
        if order.closure_cancel_date:
            return self._roll_closure_cancelled_order(order)  # type: ignore[attr-defined]
        comp = self.db.get_compensation_order(order.comp_id) if order.comp_id else None  # type: ignore[attr-defined]
        if comp is not None and comp.status == "cancelled_user":
            return None
        if order.leg_type == "manual_bot":
            bot = self.db.get_bot(order.bot_id or "")  # type: ignore[attr-defined]
            if bot is None or bot.is_paused or (order.action == "BUY" and bot.buy_paused):
                return None
        intent_id = (comp.intent_id or comp.id) if comp is not None else f"intent-{order.id}"
        days_used = (int(comp.intent_days_used or 0) if comp is not None else 0) + 1
        max_days = int(comp.intent_max_days or MANUAL_INTENT_MAX_DAYS) if comp is not None else MANUAL_INTENT_MAX_DAYS
        new_id = f"{intent_id}-d{days_used}"
        existing_roll = self.db.get_compensation_order(new_id)  # type: ignore[attr-defined]
        if existing_roll is not None:
            # Red-team P1-8: the whole-lot and odd-lot legs of ONE intent share `{intent_id}-dN`. The second leg's
            # unfilled remainder is ADDED to that row (once per order) instead of being dropped.
            if order.id in (existing_roll.rolled_order_ids or []):
                return None
            if existing_roll.status == "queued":
                existing_roll.quantity = int(existing_roll.quantity) + rem
                existing_roll.rolled_order_ids = [*(existing_roll.rolled_order_ids or []), order.id]
                is_best_open_roll = existing_roll.cap_mode == "best_open"
                existing_roll.reason = (
                    f"手動{'買進' if order.action == 'BUY' else '賣出'}開盤市價單當日未成交"
                    f"（{'整股＋零股' if self.market == 'TW' else ''}合計剩 {int(existing_roll.quantity):,} 股），次一交易日開盤續以當時最佳價成交（第 {days_used + 1}/{max_days} 個交易日）"  # type: ignore[attr-defined]
                    if is_best_open_roll
                    else (
                        f"手動{'買進' if order.action == 'BUY' else '賣出'}限價 {self._cur()}{float(order.limit_price):,.2f} 當日未成交"  # type: ignore[attr-defined]
                        f"（{'整股＋零股' if self.market == 'TW' else ''}合計剩 {int(existing_roll.quantity):,} 股），自動續掛第 {days_used + 1}/{max_days} 個交易日"  # type: ignore[attr-defined]
                    )
                )
                self.db.save_compensation_order(existing_roll)  # type: ignore[attr-defined]
                ev_m = {
                    "event": "manual_intent_rolled",
                    "compensation": existing_roll.model_dump(),
                    "symbol": order.symbol,
                    "reason": existing_roll.reason,
                }
                self._emit("manual_intent_rolled", ev_m)  # type: ignore[attr-defined]
                return ev_m
            # Already sent / finished: this leg rolls into its own sibling row of the same intent day
            new_id = f"{new_id}-{order.id}"
            if self.db.get_compensation_order(new_id) is not None:  # type: ignore[attr-defined]
                return None
        try:
            sess_d = date.fromisoformat((order.effective_et_date or order.submitted_et_date or "")[:10])
        except ValueError:
            sess_d = self._now_utc().astimezone(self._market_tz()).date()  # type: ignore[attr-defined]
        next_d = self._next_real_trading_date(sess_d)
        base = comp or QueuedCompensationOrder(
            id=new_id,
            source="spot" if order.leg_type == "spot" else "bot",
            bot_id=order.bot_id,
            bot_name=order.bot_name,
            symbol=order.symbol,
            action=order.action,
            order_type="LMT",
            leg_type=order.leg_type,  # type: ignore[arg-type]
            quantity=rem,
            original_trigger_price=float(order.limit_price),
            max_buy_limit_price=float(order.limit_price) if order.action == "BUY" else None,
            min_sell_floor_price=float(order.limit_price) if order.action == "SELL" else None,
            tif=order.tif,
            reason="",
            intent_origin_date=sess_d.isoformat(),
        )
        is_best_open = bool(comp is not None and comp.cap_mode == "best_open")
        kind = "MKT" if is_best_open else base.order_type
        scheduled = (tw_scheduled_open(sess_d.isoformat(), next_d.isoformat(),
                                       "09:00" if is_best_open else tw_comp_open_time(base))
                     if self.market == "TW" else f"{next_d:%m/%d} 開盤")
        new_item = base.model_copy(
            update={
                "id": new_id,
                "quantity": rem,
                "planned_exec_qty": None,
                "status": "queued",
                "order_type": kind,
                "cap_mode": "best_open" if is_best_open else base.cap_mode,
                "max_buy_limit_price": None if is_best_open else base.max_buy_limit_price,
                "min_sell_floor_price": None if is_best_open else base.min_sell_floor_price,
                "intent_id": intent_id,
                "intent_days_used": days_used,
                "intent_max_days": max_days,
                "intent_origin_date": base.intent_origin_date or sess_d.isoformat(),
                "target_et_date": next_d.isoformat(),
                "scheduled_open_tw": scheduled,
                "cash_deferred": False,
                "rested_et_date": None,
                "rested_during_real_rth": False,
                "wait_code": "market_closed" if is_best_open else "gap_wait",
                "reason": (
                    f"手動{'買進' if order.action == 'BUY' else '賣出'}開盤市價單當日未成交"
                    f"（剩 {rem:,} 股），次一交易日開盤續以當時最佳價成交（第 {days_used + 1}/{max_days} 個交易日）"
                    if is_best_open
                    else (
                        f"手動{'買進' if order.action == 'BUY' else '賣出'}限價 {self._cur()}{float(order.limit_price):,.2f} 當日未成交"  # type: ignore[attr-defined]
                        f"（剩 {rem:,} 股），自動續掛第 {days_used + 1}/{max_days} 個交易日"
                    )
                ),
                "resolution_note": "",
                "next_retry_at": None,
                "retry_count": 0,
                "rolled_order_ids": [order.id],
                "created_at": utc_now_iso(),
                "resolved_at": None,
            }
        )
        if days_used >= max_days:
            return self._expire_manual_intent(new_item)
        self.db.save_compensation_order(new_item)  # type: ignore[attr-defined]
        ev = {"event": "manual_intent_rolled", "compensation": new_item.model_dump(), "symbol": order.symbol, "reason": new_item.reason}
        self._emit("manual_intent_rolled", ev)  # type: ignore[attr-defined]
        return ev

    # ------------------------------------------------------------------ TW protective MKT -> LMT (A9)

    def _tw_protective_limit(self, symbol: str, action: Literal["BUY", "SELL"], quantity: int, ref_price: float) -> float:
        """Market-order protection: BUY = odd best ask or whole-lot ref +1.5% (capped at limit-up);
        SELL = odd best bid or ref -1% (floored at limit-down)."""
        ld, lu = self._get_tw_price_limits(symbol)  # type: ignore[attr-defined]
        odd = None
        if 0 < quantity < 1000:
            try:
                odd = self.broker.get_odd_lot_quote(symbol)  # type: ignore[attr-defined]
            except Exception:
                odd = None
        fresh = odd is not None and odd.book_age_sec is not None and odd.book_age_sec <= 180.0
        if action == "BUY":
            cap = ref_price * (1.0 + TW_PROTECT_BUY_PCT / 100.0)
            px = min(float(odd.ask1), cap) if (fresh and odd.ask1 and odd.ask1 > 0) else cap
            if lu and lu > 0:
                px = min(px, float(lu))
            return round_tw_price(px, symbol, "down")
        floor = ref_price * (1.0 - TW_PROTECT_SELL_PCT / 100.0)
        px = max(float(odd.bid1), floor) if (fresh and odd.bid1 and odd.bid1 > 0) else floor
        if ld and ld > 0:
            px = max(px, float(ld))
        return round_tw_price(px, symbol, "up")

    # ------------------------------------------------------------------ Off-hours MKT best-price open execution

    def _fresh_l1_book_price(
        self, symbol: str, action: Literal["BUY", "SELL"], quantity: int, live_price: float
    ) -> Optional[float]:
        """Return fresh, sane L1 counter-party quote (ask1 for BUY, bid1 for SELL) when available (zero network)."""
        if live_price <= 0 or self.market != "TW":  # type: ignore[attr-defined]
            return None
        cand: Optional[float] = None
        age: Optional[float] = None
        try:
            if 0 < quantity < 1000:
                odd = self.broker.get_odd_lot_quote(symbol)  # type: ignore[attr-defined]
                if odd is not None:
                    cand = odd.ask1 if action == "BUY" else odd.bid1
                    age = odd.book_age_sec
            else:
                fn = getattr(self.broker, "get_best_bid_ask", None)  # type: ignore[attr-defined]
                ba = fn(symbol) if callable(fn) else None
                if ba is not None:
                    bid1, ask1, age = ba
                    cand = ask1 if action == "BUY" else bid1
        except Exception:
            return None
        if cand is None or cand <= 0 or age is None or age > MKT_OPEN_BOOK_MAX_AGE_SEC:
            return None
        if abs(float(cand) - live_price) / live_price > MKT_OPEN_BOOK_MAX_DEV_PCT / 100.0:
            return None
        return float(cand)

    def _best_open_marketable_price(
        self,
        symbol: str,
        action: Literal["BUY", "SELL"],
        quantity: int,
        live_price: float,
        *,
        attempt: int = 0,
        anchor_price: Optional[float] = None,
    ) -> float:
        """Compute tightest marketable protective limit for off-hours queued MKT execution.
        Both TWSE continuous trading and US Reg NMS give price improvement down to NBBO / best ask (BUY)
        or up to NBBO / best bid (SELL), so aiming at live price + tight step-up ladder (or sane L1 ask1/bid1)
        fills at the best available opening price while bounding flash-spike slippage."""
        if live_price <= 0:
            return 0.0
        idx = max(0, min(int(attempt), len(MKT_OPEN_SLIP_LADDER_PCT) - 1))
        slip_pct = MKT_OPEN_SLIP_LADDER_PCT[idx]
        l1_px = self._fresh_l1_book_price(symbol, action, quantity, live_price)
        anchor = float(anchor_price) if (anchor_price and anchor_price > 0) else float(live_price)
        if action == "BUY":
            raw = float(live_price) * (1.0 + slip_pct / 100.0)
            if l1_px is not None and l1_px > raw:
                raw = l1_px
            if anchor > 0:
                raw = min(raw, anchor * (1.0 + MKT_OPEN_ANTI_SPIKE_PCT / 100.0))
            return self._round_market_price(  # type: ignore[attr-defined]
                raw, symbol, "up", clamp_limits=True, clamp_action="BUY"
            )
        raw = float(live_price) * (1.0 - slip_pct / 100.0)
        if l1_px is not None and l1_px < raw:
            raw = l1_px
        if anchor > 0:
            raw = max(raw, anchor * (1.0 - MKT_OPEN_ANTI_SPIKE_PCT / 100.0))
        return self._round_market_price(  # type: ignore[attr-defined]
            raw, symbol, "down", clamp_limits=True, clamp_action="SELL"
        )

    def _complete_cancelled_mkt_reprice(
        self, order: OrderRecord, comp: QueuedCompensationOrder
    ) -> Optional[dict[str, Any]]:
        """Phase A: After broker confirms cancel on a `best_open` MKT order, submit replacement once (idempotent)."""
        from ..models import SpotOrderRequest

        o = self.db.get_order_by_id(order.id)  # type: ignore[attr-defined]
        if (
            o is None
            or o.status != "cancelled"
            or not o.mkt_reprice_requested
            or o.mkt_reprice_done
            or o.user_cancel_requested
        ):
            return None
        rem = max(int(o.quantity) - int(o.filled_quantity or 0), 0)
        next_attempt = int(o.reprice_attempts or 0) + 1
        if (o.tif in ("IOC", "FOK") or comp.tif in ("IOC", "FOK")
                or rem <= 0 or next_attempt > MKT_OPEN_MAX_REPRICES or comp.status == "cancelled_user"):
            o.mkt_reprice_done = True
            o.mkt_reprice_requested = False
            o.updated_at = utc_now_iso()
            self.db.save_order(o)  # type: ignore[attr-defined]
            return None
        # Audit P1-2: trading-day bound — if the cancelled order belongs to an earlier session, NEVER send
        # a silent direct replacement today; mark reprice done and roll remainder into a visible, cancellable
        # `best_open` compensation row via `_on_order_session_expired`.
        today_et = (self.get_market_session().et_date_str or "").strip()[:10]  # type: ignore[attr-defined]
        ord_et = (o.effective_et_date or o.submitted_et_date or "").strip()[:10]
        if ord_et and today_et and ord_et < today_et:
            o.mkt_reprice_done = True
            o.mkt_reprice_requested = False
            o.updated_at = utc_now_iso()
            self.db.save_order(o)  # type: ignore[attr-defined]
            return self._on_order_session_expired(o)
        if o.action == "BUY" and self._disposition_blocks_buy(o.symbol, rem):
            return None

        rp_idem = f"mkt-rp:{o.id}"
        if (
            self.db.find_order_by_idempotency_key(rp_idem) is not None  # type: ignore[attr-defined]
            or self.db.find_orders_by_idempotency_prefix(f"{rp_idem}|twleg|")  # type: ignore[attr-defined]
        ):
            o.mkt_reprice_done = True
            o.mkt_reprice_requested = False
            o.updated_at = utc_now_iso()
            self.db.save_order(o)  # type: ignore[attr-defined]
            return None

        try:
            q = self.broker.get_quote(o.symbol)  # type: ignore[attr-defined]
        except Exception:
            return None
        if not self._is_quote_tradable(q, require_rth_ready=True):  # type: ignore[attr-defined]
            return None

        live_px = float(q.price or 0.0)
        anchor = float(o.mkt_reprice_anchor_price or o.limit_price or live_px)
        new_lmt = self._best_open_marketable_price(
            o.symbol, o.action, rem, live_px, attempt=next_attempt, anchor_price=anchor
        )
        if new_lmt <= 0:
            return None

        rp_tif: Literal["ROD", "DAY"] = "ROD" if self.market == "TW" else "DAY"  # type: ignore[attr-defined]
        if o.action == "BUY":
            _, _, other_open_buy_gross = self._get_buy_reservations(read_only=True)  # type: ignore[attr-defined]
            est_f = self._calc_fees(  # type: ignore[attr-defined]
                "BUY", rem, new_lmt, extra_monthly_vol_usd=other_open_buy_gross, symbol=o.symbol, order_type="LMT", tif=rp_tif
            )
            gate = self._evaluate_buy_cash_gate(  # type: ignore[attr-defined]
                est_f.buy_cash_reserve_net,
                candidate_gross_usd=est_f.gross_order_value_usd,
                symbol=o.symbol,
                notify_on_block=False,
                read_only=True,
                reserve_active_bots=True,
            )
            if not gate["allowed"]:
                bc = str(gate.get("block_code") or "")
                if bc in ("balance_unavailable", "cash_mismatch"):
                    return None
                eff_free = float(gate.get("effective_free_cash_usd") or 0.0)
                buf_pct = max(float(gate.get("buy_cash_buffer_pct") or 0.0), 0.0)
                rem = min(
                    rem,
                    self._calc_max_buyable_shares(  # type: ignore[attr-defined]
                        unit_price=new_lmt,
                        eff_free_cash=eff_free,
                        buf_pct=buf_pct,
                        other_open_buy_gross=other_open_buy_gross,
                        symbol=o.symbol,
                    ),
                )
                if rem <= 0:
                    o.mkt_reprice_done = True
                    o.mkt_reprice_requested = False
                    o.updated_at = utc_now_iso()
                    self.db.save_order(o)  # type: ignore[attr-defined]
                    return None
        else:
            pos = self.db.get_manual_position(o.symbol)  # type: ignore[attr-defined]
            free_sell = max(
                (pos.shares if pos else 0)
                - self._get_reserved_manual_sell_shares(o.symbol)  # type: ignore[attr-defined]
                - (self._t0_locked(manual=True, symbol=o.symbol) if self.market == "TW" else 0),  # type: ignore[attr-defined]
                0,
            )
            if self.market == "TW":  # type: ignore[attr-defined]
                free_sell = self._t1_cap(free_sell, o.symbol)
            rem = min(rem, free_sell)
            if rem <= 0:
                o.mkt_reprice_done = True
                o.mkt_reprice_requested = False
                o.updated_at = utc_now_iso()
                self.db.save_order(o)  # type: ignore[attr-defined]
                return None

        cur = self._cur()  # type: ignore[attr-defined]
        note_rp = (
            f"開盤市價自動追價第 {next_attempt}/{MKT_OPEN_MAX_REPRICES} 次"
            f"｜現價 {cur}{live_px:,.2f}，保護限價 {cur}{new_lmt:,.2f}"
        )
        try:
            res = self.place_spot_order(  # type: ignore[attr-defined]
                SpotOrderRequest(
                    symbol=o.symbol,
                    action=o.action,
                    order_type="LMT",
                    tif=rp_tif,
                    quantity=rem,
                    limit_price=new_lmt,
                    note=note_rp,
                ),
                bypass_rth_queue=True,
                comp_id=o.comp_id,
                idempotency_key=rp_idem,
                mkt_reprice_anchor_price=anchor,
                orig_order_type="MKT",
                reprice_attempts=next_attempt,
            )
        except Exception as exc:
            cls_name = type(exc).__name__
            if cls_name == "MutationCancelledError":
                raise
            if cls_name in ("_KillSwitchBlockedOrder", "_DispositionReserveFailed"):
                return None
            if cls_name == "_InsufficientFundsBlockedOrder" and getattr(exc, "block_code", "") in (
                "balance_unavailable",
                "cash_mismatch",
            ):
                return None
            if self._check_broker_healthy_for_order() is not None:  # type: ignore[attr-defined]
                return None
            logger.warning("Open MKT reprice replacement failed for %s (%s): %s", o.id, o.symbol, exc)
            o_fresh = self.db.get_order_by_id(o.id)  # type: ignore[attr-defined]
            if o_fresh is not None:
                o_fresh.mkt_reprice_done = True
                o_fresh.mkt_reprice_requested = False
                o_fresh.updated_at = utc_now_iso()
                self.db.save_order(o_fresh)  # type: ignore[attr-defined]
            return None

        o_fresh = self.db.get_order_by_id(o.id) or o  # type: ignore[attr-defined]
        o_fresh.mkt_reprice_done = True
        o_fresh.mkt_reprice_requested = False
        o_fresh.updated_at = utc_now_iso()
        self.db.save_order(o_fresh)  # type: ignore[attr-defined]
        ev = {
            "event": "open_mkt_repriced",
            "symbol": o.symbol,
            "action": o.action,
            "previous_order_id": o.id,
            "comp_id": o.comp_id,
            "quantity": rem,
            "new_limit": new_lmt,
            "attempt": next_attempt,
            "reason": note_rp,
            "result": res,
        }
        self._emit("open_mkt_repriced", ev)  # type: ignore[attr-defined]
        return ev

    def _drive_open_mkt_reprices(self) -> list[dict[str, Any]]:
        """Keep off-hours queued MKT (`best_open`) orders seeking best-price fill during RTH via
        bounded, cancel-confirmed-first protective limit repricing."""
        with self._mutation_lock("_drive_open_mkt_reprices"):  # type: ignore[attr-defined]
            settings = self.db.get_settings()  # type: ignore[attr-defined]
            if self.is_kill_switch_active(settings):  # type: ignore[attr-defined]
                return []
            session = self.get_market_session()  # type: ignore[attr-defined]
            # Overnight visibility (Audit P2): if market is closed (after-hours/weekend/holiday) and any
            # broker-confirmed cancelled `best_open` order is still waiting for replacement, immediately roll
            # it into a visible, user-cancellable `queued` `best_open` compensation row instead of hiding it overnight.
            if not session.can_execute_rth_now and not getattr(session, "is_preopen_auction", False):
                if getattr(session, "session", "") in ("after_hours", "overnight_23h", "settlement_pause", "weekend", "holiday"):
                    rolled_evs: list[dict[str, Any]] = []
                    today_et = (session.et_date_str or "").strip()[:10]
                    for cand in self.db.list_orders(limit=500):  # type: ignore[attr-defined]
                        if (
                            cand.leg_type != "spot"
                            or cand.status != "cancelled"
                            or not cand.mkt_reprice_requested
                            or cand.mkt_reprice_done
                            or cand.user_cancel_requested
                            or not cand.comp_id
                        ):
                            continue
                        o_off = self.db.get_order_by_id(cand.id)  # type: ignore[attr-defined]
                        if (
                            o_off is None
                            or o_off.status != "cancelled"
                            or not o_off.mkt_reprice_requested
                            or o_off.mkt_reprice_done
                            or o_off.user_cancel_requested
                        ):
                            continue
                        ord_et = (o_off.effective_et_date or o_off.submitted_et_date or "").strip()[:10]
                        if ord_et and today_et and ord_et > today_et:
                            continue
                        o_off.mkt_reprice_done = True
                        o_off.mkt_reprice_requested = False
                        o_off.updated_at = utc_now_iso()
                        self.db.save_order(o_off)  # type: ignore[attr-defined]
                        comp = self.db.get_compensation_order(o_off.comp_id)  # type: ignore[attr-defined]
                        if o_off.tif in ("IOC", "FOK") or (comp and comp.tif in ("IOC", "FOK")):
                            continue
                        ev_r = self._on_order_session_expired(o_off)
                        if ev_r is not None:
                            rolled_evs.append(ev_r)
                    return rolled_evs
                return []
            if (
                not session.can_execute_rth_now
                or getattr(session, "is_preopen_auction", False)
                or getattr(session, "is_closing_auction", False)
            ):
                return []
            if self._check_broker_healthy_for_order() is not None:  # type: ignore[attr-defined]
                return []

            events: list[dict[str, Any]] = []
            comp_cache: dict[str, Optional[QueuedCompensationOrder]] = {}

            def _get_comp(cid: Optional[str]) -> Optional[QueuedCompensationOrder]:
                if not cid:
                    return None
                if cid not in comp_cache:
                    comp_cache[cid] = self.db.get_compensation_order(cid)  # type: ignore[attr-defined]
                return comp_cache[cid]

            # Phase A: Complete any broker-confirmed cancelled orders waiting for their replacement
            for cand in self.db.list_orders(limit=500):  # type: ignore[attr-defined]
                if (
                    cand.leg_type != "spot"
                    or cand.status != "cancelled"
                    or not cand.mkt_reprice_requested
                    or cand.mkt_reprice_done
                    or cand.user_cancel_requested
                    or not cand.comp_id
                ):
                    continue
                # Audit P1-1: re-fetch fresh row before any write or replacement send
                o = self.db.get_order_by_id(cand.id)  # type: ignore[attr-defined]
                if (
                    o is None
                    or o.leg_type != "spot"
                    or o.status != "cancelled"
                    or not o.mkt_reprice_requested
                    or o.mkt_reprice_done
                    or o.user_cancel_requested
                    or not o.comp_id
                ):
                    continue
                comp = _get_comp(o.comp_id)
                if comp is None or comp.source != "spot" or comp.cap_mode != "best_open":
                    o.mkt_reprice_done = True
                    o.mkt_reprice_requested = False
                    o.updated_at = utc_now_iso()
                    self.db.save_order(o)  # type: ignore[attr-defined]
                    continue
                ev = self._complete_cancelled_mkt_reprice(o, comp)
                if ev is not None:
                    events.append(ev)

            # Phase B: Request cancel on working `best_open` orders that have rested past cooldown behind market
            now_dt = self._now_utc()  # type: ignore[attr-defined]
            open_ids = [cand.id for cand in self.db.list_open_orders()]  # type: ignore[attr-defined]
            for oid in open_ids:
                # Audit P1-1: ALWAYS re-read fresh row on every iteration — prior iteration's `_request_cancel_order`
                # runs `sync_broker_orders()` which can book fills/status transitions on OTHER open orders!
                o = self.db.get_order_by_id(oid)  # type: ignore[attr-defined]
                if (
                    o is None
                    or o.leg_type != "spot"
                    or o.tif in ("IOC", "FOK")
                    or o.status not in ("submitted", "partially_filled")
                    or not o.broker_order_id
                    or not o.comp_id
                    or o.user_cancel_requested
                    or o.mkt_reprice_requested
                    or o.mkt_reprice_done
                    or int(o.reprice_attempts or 0) >= MKT_OPEN_MAX_REPRICES
                ):
                    continue
                rem = max(int(o.quantity) - int(o.filled_quantity or 0), 0)
                if rem <= 0:
                    continue
                if o.action == "BUY" and self._disposition_blocks_buy(o.symbol, rem):
                    continue
                comp = _get_comp(o.comp_id)
                if (
                    comp is None
                    or comp.source != "spot"
                    or comp.cap_mode != "best_open"
                    or comp.tif in ("IOC", "FOK")
                    or comp.status == "cancelled_user"
                ):
                    continue
                ref_ts = (o.last_reprice_at or o.created_at or "").strip()
                if ref_ts:
                    try:
                        rdt = datetime.fromisoformat(ref_ts.replace("Z", "+00:00"))
                        if rdt.tzinfo is None:
                            rdt = rdt.replace(tzinfo=timezone.utc)
                        disp = self._disposition(o.symbol)
                        cooldown = (
                            max(MKT_OPEN_REPRICE_COOLDOWN_SEC, float(disp.match_interval_min) * 60.0)
                            if (disp is not None and disp.match_interval_min > 0)
                            else MKT_OPEN_REPRICE_COOLDOWN_SEC
                        )
                        if (now_dt - rdt).total_seconds() < cooldown:
                            continue
                    except ValueError:
                        pass
                try:
                    q = self.broker.get_quote(o.symbol)  # type: ignore[attr-defined]
                except Exception:
                    continue
                if not self._is_quote_tradable(q, require_rth_ready=True):  # type: ignore[attr-defined]
                    continue
                live_px = float(q.price or 0.0)
                if live_px <= 0:
                    continue
                next_attempt = int(o.reprice_attempts or 0) + 1
                anchor = float(o.mkt_reprice_anchor_price or o.limit_price or live_px)
                desired = self._best_open_marketable_price(
                    o.symbol, o.action, rem, live_px, attempt=next_attempt, anchor_price=anchor
                )
                tick = tw_tick_size(float(o.limit_price), is_tw_etf(o.symbol)) if self.market == "TW" else 0.01  # type: ignore[attr-defined]
                if o.action == "BUY":
                    behind_mkt = (desired > float(o.limit_price) + tick / 2.0) and (
                        live_px >= float(o.limit_price) - 1e-9
                    )
                else:
                    behind_mkt = (desired < float(o.limit_price) - tick / 2.0) and (
                        live_px <= float(o.limit_price) + 1e-9
                    )
                if not behind_mkt:
                    continue

                # Re-verify fresh snapshot immediately before persisting flag (never overwrite fills)
                o = self.db.get_order_by_id(oid)  # type: ignore[attr-defined]
                if (
                    o is None
                    or o.tif in ("IOC", "FOK")
                    or o.status not in ("submitted", "partially_filled")
                    or max(int(o.quantity) - int(o.filled_quantity or 0), 0) <= 0
                    or o.user_cancel_requested
                    or o.mkt_reprice_requested
                    or o.mkt_reprice_done
                ):
                    continue
                o.mkt_reprice_requested = True
                o.updated_at = utc_now_iso()
                self.db.save_order(o)  # type: ignore[attr-defined]
                confirmed, _pending, _failed, c_evs = self._request_cancel_order(  # type: ignore[attr-defined]
                    o,
                    f"開盤市價單未成交，自動撤舊單改掛最新最佳價（第 {next_attempt}/{MKT_OPEN_MAX_REPRICES} 次）",
                )
                events.extend(c_evs)
                if confirmed:
                    ev = self._complete_cancelled_mkt_reprice(o, comp)
                    if ev is not None:
                        events.append(ev)
            return events

    # ------------------------------------------------------------------ ex-dividend / ex-right (A4)

    def _tw_corp_action_owners(self, bots: list[BotConfig]) -> tuple[dict[str, list[BotConfig]], dict[str, list[BotConfig]]]:
        """(ordinary bots by symbol, Custom ETF bots by constituent symbol) for the TW corporate-action checks
        (red-team P1-15: an ETF bot's constituents are real holdings exposed to ex-rights too)."""
        plain: dict[str, list[BotConfig]] = {}
        etf: dict[str, list[BotConfig]] = {}
        for b in bots:
            if not b.custom_etf_id:
                plain.setdefault(b.symbol, []).append(b)
                continue
            try:
                etf_def = self.db.get_custom_etf(b.custom_etf_id)  # type: ignore[attr-defined]
            except Exception:
                etf_def = None
            syms = {c.symbol for c in b.etf_constituents if c.shares > 0}
            if etf_def is not None:
                syms |= {c.symbol for c in etf_def.constituents}
            for s in syms:
                etf.setdefault(s, []).append(b)
        return plain, etf

    def _close_quote_is_final(self, q: Quote, today: str, now_tw: datetime) -> bool:
        """The recorded close must be the 13:30 closing-auction result, not a 13:25 print still sitting in a cache."""
        if now_tw.time() >= TW_CLOSE_ACCEPT_ANY_FROM:
            return True
        try:
            ts = datetime.fromisoformat(str(q.timestamp or "").replace("Z", "+00:00"))
        except ValueError:
            return True  # no usable timestamp: the 13:35 wall-clock rule alone applies
        ts_tw = (ts if ts.tzinfo else ts.replace(tzinfo=timezone.utc)).astimezone(TW_TZ)
        if ts_tw.date().isoformat() != today:
            return ts_tw.date().isoformat() > today
        return ts_tw.time() >= time(13, 30)

    def _record_tw_closes(self, bots: list[BotConfig], session: MarketSessionInfo) -> None:
        """Record each held/traded TW symbol's official close for tomorrow's reference check. Red-team P1-2: only
        from 13:35 (the 13:30 closing call auction is final), and a newer real close later the same day overwrites."""
        if self.market != "TW" or session.session != "after_hours":  # type: ignore[attr-defined]
            return
        today = (session.et_date_str or "").strip()
        try:
            if not today or not is_twse_trading_day(date.fromisoformat(today)):
                return
        except ValueError:
            return
        now_tw = self._now_utc().astimezone(TW_TZ)  # type: ignore[attr-defined]
        if now_tw.date().isoformat() == today and now_tw.time() < TW_CLOSE_RECORD_FROM:
            return
        plain, etf = self._tw_corp_action_owners(bots)
        for sym in sorted(set(plain) | set(etf)):
            try:
                q = self.broker.get_quote(sym)  # type: ignore[attr-defined]
            except Exception:
                continue
            if q is None or q.is_override or not self._is_quote_usable_for_valuation(q):  # type: ignore[attr-defined]
                continue
            if not self._close_quote_is_final(q, today, now_tw):
                continue
            close_px = float(q.price)
            prev = self._tw_close_recorded.get(sym)
            if prev is not None and prev[0] == today and abs(prev[1] - close_px) < 1e-9:
                continue
            try:
                self.db.set_kv(f"tw_close:{sym}", json.dumps({"date": today, "close": close_px}))  # type: ignore[attr-defined]
                self._tw_close_recorded[sym] = (today, close_px)
            except Exception:
                logger.exception("Failed recording TW close for %s", sym)

    def _ex_rights_schedule(self, today_s: str) -> Optional[dict[str, dict[str, str]]]:
        """Merged TWSE + TPEx schedule, cached for the day once fetched. A FAILED fetch (None) is not cached for the
        day: it is retried after 10 minutes (red-team P2-3)."""
        c = self._ex_rights_cache
        now_m = self._mono()  # type: ignore[attr-defined]
        stale_fail = c.get("data") is None and now_m - float(c.get("fail_mono", -1e9)) >= 600.0
        if c["date"] != today_s or stale_fail:
            try:
                c["data"] = self._ex_rights_fetcher()
            except Exception:
                c["data"] = None
            c["date"] = today_s
            c["fail_mono"] = now_m if c["data"] is None else -1e9
        return c["data"]

    def _check_tw_corporate_actions(self, bots: list[BotConfig]) -> list[dict[str, Any]]:
        """Trading morning, once per symbol per day: today's contract reference vs our recorded previous close."""
        if self.market != "TW":  # type: ignore[attr-defined]
            return []
        now_tw = self._now_utc().astimezone(TW_TZ)  # type: ignore[attr-defined]
        today = now_tw.date()
        if not is_twse_trading_day(today) or not (time(8, 0) <= now_tw.time() < time(13, 30)):
            return []
        today_s = today.isoformat()
        try:
            raw = self.db.get_kv(CORP_CHECKED_KV)  # type: ignore[attr-defined]
            rec = json.loads(raw) if raw else {}
        except Exception:
            rec = {}
        done: set[str] = set(rec.get("symbols") or []) if rec.get("date") == today_s else set()
        prev_d = prev_twse_trading_day(today).isoformat()
        by_sym, etf_by_sym = self._tw_corp_action_owners(bots)
        events: list[dict[str, Any]] = []
        etf_actions: dict[str, dict[str, tuple[str, float, float, float]]] = {}
        changed = False
        for sym in sorted(set(by_sym) | set(etf_by_sym)):
            if sym in done:
                continue
            try:
                ref = float(self.broker.get_reference_price(sym) or 0.0)  # type: ignore[attr-defined]
            except Exception:
                ref = 0.0
            if ref <= 0:
                continue  # today's contract not fresh yet: check again on the next tick
            done.add(sym)
            changed = True
            try:
                close_rec = json.loads(self.db.get_kv(f"tw_close:{sym}") or "{}")  # type: ignore[attr-defined]
            except Exception:
                close_rec = {}
            close = float(close_rec.get("close") or 0.0)
            if close_rec.get("date") != prev_d or close <= 0:
                continue  # no trustworthy previous close: never guess
            if abs(ref - close) <= tw_tick_size(close, is_tw_etf(sym)) + 1e-9:
                continue  # normal day: reference == previous close
            ratio = ref / close
            kind = self._effective_corporate_action_kind(
                classify_corporate_action(sym, today_s, self._ex_rights_schedule(today_s)), ratio
            )
            for b in by_sym.get(sym, []):
                fresh = self.db.get_bot(b.id) or b  # type: ignore[attr-defined]
                if kind == "cash_dividend":
                    events.append(self._apply_ex_dividend(fresh, ratio, close, ref))
                elif kind == "rights":
                    events.append(self._pause_for_corporate_action(fresh, ratio, close, ref, kind))
                else:
                    events.append(self._buy_pause_for_unknown_corporate_action(fresh, sym, ratio, close, ref))
            for b in etf_by_sym.get(sym, []):
                etf_actions.setdefault(b.id, {})[sym] = (kind, ratio, close, ref)
        for bot_id, acts in etf_actions.items():
            fresh_etf_bot = self.db.get_bot(bot_id)  # type: ignore[attr-defined]
            if fresh_etf_bot is not None:
                events.extend(self._handle_etf_bot_corporate_actions(fresh_etf_bot, acts, prev_d))
        if changed:
            try:
                self.db.set_kv(CORP_CHECKED_KV, json.dumps({"date": today_s, "symbols": sorted(done)}))  # type: ignore[attr-defined]
            except Exception:
                logger.exception("Failed persisting corporate-action check state")
        return events

    @staticmethod
    def _effective_corporate_action_kind(kind: str, ratio: float) -> str:
        """First principles on top of the schedule: no distribution can RAISE the reference above the previous close,
        and no plausible cash dividend cuts it by more than 20% -> such a move is a confirmed share-count change
        (capital reduction / split) even when the schedule does not list it."""
        if ratio > 1.0 + 1e-9:
            return "rights"
        if kind == "unknown" and ratio < CORP_CASH_DIV_MIN_RATIO:
            return "rights"
        return kind

    def _buy_pause_for_unknown_corporate_action(
        self, bot: BotConfig, sym: str, ratio: float, close: float, ref: float
    ) -> dict[str, Any]:
        """Red-team P1-2: a reference change NOT announced in the TWSE/TPEx schedule (or the schedule could not be
        fetched) only stops NEW buys. Take-profit and trailing-stop exits keep protecting the position (their
        orders are never pulled); the user confirms the price basis and re-enables buying."""
        cur = self._cur()  # type: ignore[attr-defined]
        note = (
            f"{sym} 今日參考價 {cur}{ref:,.2f} 與前收 {cur}{close:,.2f} 不符（係數 {ratio:.4f}），"
            "未列於除權息預告（或預告暫時無法取得）"
        )
        if not bot.buy_paused:
            bot = self._halt_bot_buys(bot, f"{note}，暫停買進待確認")  # type: ignore[attr-defined]
        bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
        bot.buy_pause_reason = "corporate_action"
        bot.corporate_action_note = note
        self.db.save_bot(bot)  # type: ignore[attr-defined]
        ev = {
            "event": "corporate_action_buy_paused",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": sym,
            "ratio": round(ratio, 6),
            "reason": f"{note}：已暫停買進（停利與移動停利照常保護持倉、出場單不撤），請確認價位後再恢復買進",
        }
        self._emit("corporate_action_buy_paused", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    def _handle_etf_bot_corporate_actions(
        self, bot: BotConfig, acts: dict[str, tuple[str, float, float, float]], prev_d: str
    ) -> list[dict[str, Any]]:
        """Red-team P1-15: corporate actions on a Custom ETF bot's TW constituents.
        - any share-count change (除權 / split / capital reduction) -> pause the whole bot for confirmation;
        - any unannounced reference change -> stop buys only (exits keep running);
        - only pure cash dividends -> scale the bot's NAV-denominated lines by the basket's exact NAV ratio
          (falls back to a buy pause when the ratio cannot be computed)."""
        cur = self._cur()  # type: ignore[attr-defined]
        desc = "、".join(
            f"{s}（參考價 {cur}{ref:,.2f}／前收 {cur}{close:,.2f}）" for s, (_k, _r, close, ref) in sorted(acts.items())
        )
        kinds = {k for k, _r, _c, _ref in acts.values()}
        if "rights" in kinds:
            _k, ratio_w, close_w, ref_w = max(acts.values(), key=lambda v: abs(v[1] - 1.0))  # the biggest move
            return [self._pause_for_corporate_action(bot, ratio_w, close_w, ref_w, "rights", subject=f"成分股 {desc}")]
        if "unknown" in kinds:
            return [self._etf_unknown_buy_pause(bot, desc)]
        nav_ratio = self._etf_nav_ratio(bot, {s: r for s, (_k, r, _c, _f) in acts.items()}, prev_d)
        if nav_ratio is None:
            return [self._etf_unknown_buy_pause(bot, desc, cash_only=True)]
        return [self._apply_etf_bot_ex_dividend(bot, nav_ratio, desc)]

    def _etf_unknown_buy_pause(self, bot: BotConfig, desc: str, *, cash_only: bool = False) -> dict[str, Any]:
        note = (
            f"成分股 {desc} 今日除息，但無法精算合成淨值調整係數"
            if cash_only
            else f"成分股 {desc} 參考價異動未列於除權息預告（或預告暫時無法取得）"
        )
        if not bot.buy_paused:
            bot = self._halt_bot_buys(bot, f"{note}，暫停買進待確認")  # type: ignore[attr-defined]
        bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
        bot.buy_pause_reason = "corporate_action"
        bot.corporate_action_note = note
        self.db.save_bot(bot)  # type: ignore[attr-defined]
        ev = {
            "event": "corporate_action_buy_paused",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": bot.symbol,
            "reason": f"自組 ETF 機器人 {bot.name}：{note}，已暫停買進（停利與移動停利照常保護持倉），請確認後再恢復買進",
        }
        self._emit("corporate_action_buy_paused", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    def _etf_nav_ratio(self, bot: BotConfig, ratios: dict[str, float], prev_d: str) -> Optional[float]:
        """Synthetic NAV is linear: NAV ∝ Σ w_i · p_i / base_i. With yesterday's closes p_i, a pure cash dividend
        moves NAV by exactly Σ c_i · r_i / Σ c_i (c_i = w_i · close_i / base_i). None when any input is missing."""
        try:
            etf_def = self.db.get_custom_etf(bot.custom_etf_id or "")  # type: ignore[attr-defined]
        except Exception:
            etf_def = None
        if etf_def is None or not etf_def.constituents:
            return None
        num = den = 0.0
        for c in etf_def.constituents:
            base = float(etf_def.base_prices.get(c.symbol) or 0.0)
            try:
                rec = json.loads(self.db.get_kv(f"tw_close:{c.symbol}") or "{}")  # type: ignore[attr-defined]
            except Exception:
                rec = {}
            close = float(rec.get("close") or 0.0)
            if base <= 0 or close <= 0 or rec.get("date") != prev_d:
                return None
            contrib = (float(c.target_weight_pct) / 100.0) * close / base
            num += contrib * float(ratios.get(c.symbol, 1.0))
            den += contrib
        if den <= 0:
            return None
        return num / den

    def _apply_etf_bot_ex_dividend(self, bot: BotConfig, nav_ratio: float, desc: str) -> dict[str, Any]:
        """Scale a Custom ETF bot's NAV-denominated lines (unfired buy triggers, reference / trailing high, T1 anchor,
        Tier 3 stop line). Cost basis and the per-tick NAV-scale avg cost alignment are untouched."""

        def _sc(p: Optional[float]) -> Optional[float]:
            return round(float(p) * nav_ratio, 2) if (p is not None and p > 0) else p

        for tr in bot.tranches:
            if tr.status == "waiting" and not tr.etf_fired_date:
                tr.trigger_price = float(_sc(tr.trigger_price) or tr.trigger_price)
        bot.t1_anchor_price = _sc(bot.t1_anchor_price)
        bot.reference_high = float(_sc(bot.reference_high) or bot.reference_high)
        bot.trailing_high_price = float(_sc(bot.trailing_high_price) or bot.trailing_high_price)
        if len(bot.tp_tiers) >= 3 and bot.tp_tiers[2].target_price:
            bot.tp_tiers[2].target_price = _sc(bot.tp_tiers[2].target_price)
        self.db.save_bot(bot)  # type: ignore[attr-defined]
        ev = {
            "event": "ex_dividend_adjusted",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": bot.symbol,
            "ratio": round(nav_ratio, 6),
            "reason": (
                f"自組 ETF 機器人 {bot.name} 成分股 {desc} 今日除息：合成淨值係數 {nav_ratio:.4f}，"
                "已將未觸發買點、移動停利高點與錨點等比換算，帳務成本不變"
            ),
        }
        self._emit("ex_dividend_adjusted", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    def _apply_ex_dividend(self, bot: BotConfig, ratio: float, close: float, ref: float) -> dict[str, Any]:
        """Pure cash dividend: scale every price line by `ratio` on the TW tick; accounting cost basis untouched."""
        sym = bot.symbol

        def _sc(p: Optional[float], direction: Literal["nearest", "down", "up"]) -> Optional[float]:
            if p is None or p <= 0:
                return p
            return round_tw_price(float(p) * ratio, sym, direction)

        for tr in bot.tranches:
            if tr.status != "filled":
                tr.trigger_price = float(_sc(tr.trigger_price, "down") or tr.trigger_price)
            if tr.immediate_anchor_price:
                tr.immediate_anchor_price = _sc(tr.immediate_anchor_price, "nearest")
        bot.t1_anchor_price = _sc(bot.t1_anchor_price, "nearest")
        bot.reference_high = float(_sc(bot.reference_high, "nearest") or bot.reference_high)
        bot.trailing_high_price = float(_sc(bot.trailing_high_price, "nearest") or bot.trailing_high_price)
        if bot.avg_cost > 0:
            # Price basis of the TP lines only (total_cost_basis = accounting cost stays exactly as booked)
            bot.avg_cost = round(bot.avg_cost * ratio, 4)
        for t in bot.tp_tiers:
            if t.target_price:
                t.target_price = _sc(t.target_price, "down" if t.tier == 3 else "up")
        self.db.save_bot(bot)  # type: ignore[attr-defined]
        cur = self._cur()  # type: ignore[attr-defined]
        ev = {
            "event": "ex_dividend_adjusted",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": sym,
            "ratio": round(ratio, 6),
            "prev_close": close,
            "reference": ref,
            "reason": (
                f"{sym} 今日除息：參考價 {cur}{ref:,.2f}／前收 {cur}{close:,.2f}（係數 {ratio:.4f}），"
                "已將買點、停利、移動停利高點與錨點等比換算並對齊台股檔位，帳務成本不變"
            ),
        }
        self._emit("ex_dividend_adjusted", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    def _pause_for_corporate_action(
        self, bot: BotConfig, ratio: float, close: float, ref: float, kind: str, *, subject: str = ""
    ) -> dict[str, Any]:
        """Confirmed share-count change (除權 / 權息 / split / capital reduction): pause until the user confirms."""
        self._pause_bot_resources(bot, "偵測到除權／股數變動，暫停機器人待使用者確認")  # type: ignore[attr-defined]
        bot = self.db.get_bot(bot.id) or bot  # type: ignore[attr-defined]
        cur = self._cur()  # type: ignore[attr-defined]
        why = "除權（股票股利／增資）" if ratio <= 1.0 else "參考價高於前收（減資／合股）"
        what = subject or f"{bot.symbol} 今日參考價 {cur}{ref:,.2f} 與前收 {cur}{close:,.2f} 不符"
        note = f"{what}（係數 {ratio:.4f}，{why}）"
        bot.is_paused = True
        bot.status = "paused"
        bot.pause_reason = "corporate_action"
        bot.auto_resume_at = None
        bot.corporate_action_note = note
        self.db.save_bot(bot)  # type: ignore[attr-defined]
        _ = kind
        ev = {
            "event": "corporate_action_paused",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": bot.symbol,
            "ratio": round(ratio, 6),
            "reason": f"{note}，涉及股數變動，已暫停機器人並撤銷掛單；請確認庫存與價位後再手動恢復",
        }
        self._emit("corporate_action_paused", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return ev

    # ------------------------------------------------------------------ misc

    @staticmethod
    def _mono_now() -> float:
        return _time.monotonic()
