"""Wave 1 (P0) engine guards, mixed into `StrategyEngine`.

- Reject classification: only `other` escalates BUY backoff / auto-cooldown; protective exits get their own short
  SELL backoff and are never paused or blocked by BUY-side rejections.
- Stream heartbeat: a held symbol that has not printed for 15+ min (locked limit-down, illiquid, disposition
  call-auction) is still evaluated for EXITS while the broker stream is alive and the contract is today's.
- Session close-out: DAY/ROD orders still working at the broker after the close are closed locally as `expired`
  (filled part kept, legs unlocked) instead of turning into next-day `needs_review`; only orders that vanish
  abnormally intraday go to `needs_review`.
- Open facts beat the calendar (TW): no real print / no fresh contract by 09:05 -> observed closure (typhoon):
  contract re-fetch stops, T+2 skips the day, every queued reservation is rolled to the next real trading day.
- CA expiry warning, SinoPac 06:00–08:00 maintenance silence, TW odd-lot book pricing, 13:25 closing auction rules.
"""

from __future__ import annotations

import json
import logging
import time
from datetime import date, datetime, timedelta, timezone
from typing import Any, Literal, Optional

from ..brokers.base import (
    fresh_us_source,
    fresh_tw_source,
    BROKER_ERROR_CLOSING_AUCTION,
    ORDER_DETAIL_INACTIVE_PENDING,
    BrokerOrderResult,
    BrokerOrderUpdate,
)
from ..database import utc_now_iso
from ..models import BotConfig, OrderRecord, Quote
from . import order_evidence as evidence
from .spot_receipt import tw_open_time
from .market_hours import (
    ET_TZ,
    TW_TZ,
    MarketSessionInfo,
    decide_tw_market_open_state,
    is_sinopac_maintenance_window,
    is_twse_scheduled_trading_day,
    is_twse_trading_day,
    market_close_datetime,
    observed_twse_closures,
    register_observed_twse_closure,
    unregister_observed_twse_closure,
)
from .odd_lot_pricing import odd_lot_limit_price
from .reject_classifier import (
    classify_rejection,
    is_counting_rejection,
    non_counting_retry_delay_sec,
    reject_label_zh,
)

logger = logging.getLogger(__name__)

SESSION_CLOSE_GRACE_SEC = 120.0
INTRADAY_VANISH_MIN_POLLS = 3
INTRADAY_VANISH_MIN_SEC = 120.0
DAY_TIFS = ("DAY", "ATC", "ROD", "IOC", "FOK")
WORKING_STATUSES = ("submitted", "partially_filled", "cancel_pending")
OBSERVED_CLOSURES_KV = "observed_twse_closures"
TWSE_CALENDAR_KV = "twse_holiday_schedule"
CLOSURE_ROLLED_KV_PREFIX = "tw_closure_rolled:"


def _parse_iso_utc(raw: Optional[str]) -> Optional[datetime]:
    if not raw:
        return None
    try:
        dt = datetime.fromisoformat(raw)
    except Exception:
        return None
    return dt if dt.tzinfo is not None else dt.replace(tzinfo=timezone.utc)


class P0GuardsMixin:
    # ---------------- clocks (overridable in tests) ----------------

    def _now_utc(self) -> datetime:
        from . import strategy_engine as _se  # module helper `_utc_now` is the project's patchable clock

        return _se._utc_now()

    def _mono(self) -> float:
        return time.monotonic()

    def _init_p0_state(self) -> None:
        self._vanish_seen: dict[str, tuple[float, int]] = {}
        self._tw_open_states: dict[str, str] = {}
        self._tw_open_probe_last_mono: float = 0.0
        self._ca_warn_last_key: str = ""
        self._reject_notify_last: dict[str, float] = {}
        self._load_market_calendar_overlays()

    # ---------------- (4) rejection classification ----------------

    @staticmethod
    def _bot_in_sell_reject_backoff(bot: BotConfig) -> bool:
        until = _parse_iso_utc(bot.sell_reject_backoff_until)
        return bool(until and datetime.now(timezone.utc) < until)

    @staticmethod
    def _is_exit_only_cooldown(bot: BotConfig) -> bool:
        """`auto_reject_cooldown` suspends NEW BUYS only: a holding bot keeps evaluating its protective exits."""
        return bool((bot.is_paused or bot.status == "paused") and bot.pause_reason == "auto_reject_cooldown")

    def _should_push_rejection(self, bot_id: str, side: str, category: str) -> bool:
        if is_counting_rejection(category):
            return True
        key = f"{bot_id}:{side}:{category}"
        now = self._mono()
        last = self._reject_notify_last.get(key)
        if last is not None and now - last < 600.0:
            return False
        self._reject_notify_last[key] = now
        return True

    def _record_side_rejection(self, bot: BotConfig, reason: str, side: str, category: str) -> None:
        """SELL side / non-counting BUY side: fixed short waits, never escalates into a bot pause."""
        now_dt = datetime.now(timezone.utc)
        bot.last_reject_reason = (reason or "")[:240]
        bot.last_reject_category = category
        if side == "SELL":
            if is_counting_rejection(category):
                bot.sell_consecutive_rejects = int(bot.sell_consecutive_rejects or 0) + 1
                exp = min(max(bot.sell_consecutive_rejects - 1, 0), 6)
                delay = min(15 * (2 ** exp), 120)
            else:
                delay = non_counting_retry_delay_sec(category, "SELL")
            bot.sell_reject_backoff_until = (now_dt + timedelta(seconds=delay)).isoformat()
            return
        bot.reject_backoff_until = (now_dt + timedelta(seconds=non_counting_retry_delay_sec(category, "BUY"))).isoformat()

    # ---------------- (5) stream heartbeat exit tradability ----------------

    def _is_quote_exit_tradable(self, quote: Optional[Quote], session: Optional[MarketSessionInfo] = None) -> bool:
        """A TW stream heartbeat can support an exit only at a current, locked daily limit."""
        if quote is None:
            return False
        sess = session or self.get_market_session()  # type: ignore[attr-defined]
        if self._is_quote_tradable(quote, require_rth_ready=sess.is_rth):  # type: ignore[attr-defined]
            return True
        if self._is_paper_broker() or not sess.is_rth:  # type: ignore[attr-defined]
            return False
        if quote.is_halted or quote.is_override or quote.price <= 0:
            return False
        if quote.source not in ("shioaji_tw", "shioaji_us"):
            return False
        if quote.source == "shioaji_us" and not fresh_us_source(quote):
            return False
        try:
            if quote.source == "shioaji_tw":
                if not fresh_tw_source(quote):
                    return False
                down, up = self.broker.get_price_limits(quote.symbol)
                if not ((quote.tw_limit_down_locked and quote.price == down)
                        or (quote.tw_limit_up_locked and quote.price == up)):
                    return False
            live = self.broker.quote_liveness(quote.symbol)  # type: ignore[attr-defined]
        except Exception:
            live = None
        return bool(live is not None and live.stream_alive and live.symbol_session_today)

    # ---------------- (2) TW odd-lot pricing & subscriptions ----------------

    def _tw_odd_lot_adjusted_limit(
        self, action: Literal["BUY", "SELL"], quantity: int, symbol: str, intended_limit: float, common_ref: float
    ) -> float:
        if self.market != "TW" or quantity <= 0 or quantity >= 1000 or self._is_paper_broker():  # type: ignore[attr-defined]
            return intended_limit
        try:
            odd = self.broker.get_odd_lot_quote(symbol)  # type: ignore[attr-defined]
        except Exception:
            odd = None
        raw = odd_lot_limit_price(action, intended_limit, common_ref, odd)
        if abs(raw - intended_limit) < 1e-9:
            return intended_limit
        return self._round_market_price(  # type: ignore[attr-defined]
            raw, symbol, "up" if action == "BUY" else "down", clamp_limits=True, clamp_action=action
        )

    def _odd_lot_subscription_symbols(self, bots: list[BotConfig], manual: list[Any], custom_etfs: list[Any]) -> list[str]:
        """Symbols needing the intraday odd-lot streams: odd-share holdings, open/queued odd legs, active TW bots."""
        if self.market != "TW":  # type: ignore[attr-defined]
            return []
        out: list[str] = []

        def _add(sym: str) -> None:
            if sym and sym not in out:
                out.append(sym)

        for b in bots:
            if b.custom_etf_id:
                for c in b.etf_constituents:
                    if c.shares % 1000:
                        _add(c.symbol)
                continue
            if b.total_shares % 1000 or (not b.is_paused and b.status != "paused"):
                _add(b.symbol)
        for mp in manual:
            if getattr(mp, "shares", 0) % 1000:
                _add(mp.symbol)
        for etf in custom_etfs:
            for c in etf.constituents:
                if c.shares % 1000:
                    _add(c.symbol)
        try:
            for o in self.db.list_open_orders():  # type: ignore[attr-defined]
                if int(o.quantity) < 1000:
                    _add(o.symbol)
            for c in self.db.list_compensation_orders(status="queued"):  # type: ignore[attr-defined]
                if int(c.quantity) % 1000:
                    _add(c.symbol)
        except Exception:
            pass
        return out

    # ---------------- (2) P0-7 closing auction ----------------

    def _closing_auction_block(self, order_type: str, tif: str, session=None, *, orig_order_type=None) -> Optional[BrokerOrderResult]:
        if self.market != "TW":  # type: ignore[attr-defined]
            return None
        try:
            sess = session if session is not None else self.get_market_session()  # type: ignore[attr-defined]
            closing = sess.is_closing_auction
            if type(closing) is not bool:
                raise ValueError("missing auction flag")
        except Exception:
            return BrokerOrderResult(
                broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0,
                message="無法確認台股交易時段，暫停送單（未送出），待時段恢復後再試",
                error_code=BROKER_ERROR_CLOSING_AUCTION,
            )
        immediate = (tif or "").upper() in ("IOC", "FOK")
        if immediate and getattr(sess, "is_preopen_auction", False):
            return BrokerOrderResult(
                broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0,
                message="台股盤前不支援 IOC／FOK（未送出），請等待 09:00 盤中交易",
                error_code=BROKER_ERROR_CLOSING_AUCTION,
            )
        if closing and (orig_order_type == "MKT" or order_type == "MKT" or immediate):
            return BrokerOrderResult(
                broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0,
                message="台股 13:25–13:30 收盤集合競價期間禁止市價／IOC／FOK 委託（未送出），請改用 ROD 限價",
                error_code=BROKER_ERROR_CLOSING_AUCTION,
            )
        return None

    # ---------------- (3) session close-out & intraday vanish ----------------

    def _order_session_date(self, o: OrderRecord) -> Optional[date]:
        raw = (o.effective_et_date or o.submitted_et_date or "").strip()
        if raw:
            try:
                return date.fromisoformat(raw[:10])
            except ValueError:
                pass
        created = _parse_iso_utc(o.created_at)
        if created is None:
            return None
        return created.astimezone(TW_TZ if self.market == "TW" else ET_TZ).date()  # type: ignore[attr-defined]

    def _order_session_closed(self, o: OrderRecord, now_utc: Optional[datetime] = None) -> bool:
        """True once the order's own regular session has closed (+grace) AND the order existed before that close."""
        if (o.tif or "DAY").upper() not in DAY_TIFS:
            return False
        sd = self._order_session_date(o)
        created = _parse_iso_utc(o.created_at)
        if sd is None or created is None:
            return False
        close_dt = market_close_datetime(self.market, sd).astimezone(timezone.utc)  # type: ignore[attr-defined]
        now = now_utc or self._now_utc()
        return created < close_dt and now >= close_dt + timedelta(seconds=SESSION_CLOSE_GRACE_SEC)

    def _expire_order_after_close(self, o: OrderRecord, broker_note: str = "") -> dict[str, Any]:
        rem = max(int(o.quantity) - int(o.filled_quantity or 0), 0)
        mkt_lbl = "台股" if self.market == "TW" else "美股"  # type: ignore[attr-defined]
        with self.db.atomic():  # type: ignore[attr-defined]
            o.status = "expired"
            o.updated_at = utc_now_iso()
            o.next_cancel_retry_at = None
            o.note = (
                f"{o.note} | {mkt_lbl}收盤後券商仍列為未成交，{o.tif} 當日單已自然失效，由引擎本機結案"
                f"（已成交 {int(o.filled_quantity or 0)}/{int(o.quantity)} 股，未成交 {rem} 股解除鎖定）"
                + (f"｜{broker_note}" if broker_note else "")
            )
            self.db.save_order(o)  # type: ignore[attr-defined]
            self._revert_bot_leg_after_cancel(o)  # type: ignore[attr-defined]
            roll = self._settle_session_expiry(o)  # type: ignore[attr-defined]
        with self._bal_cache_lock:  # type: ignore[attr-defined]
            self._post_bal_snap_buy_orders.pop(o.id, None)  # type: ignore[attr-defined]
        self._invalidate_live_balance_cache()  # type: ignore[attr-defined]
        self._vanish_seen.pop(o.id, None)
        ev = {
            "event": "order_expired",
            "order": o.model_dump(),
            "reason": (
                f"{o.tif} 當日委託收盤自然失效（已成交 {int(o.filled_quantity or 0)}/{int(o.quantity)} 股），"
                + (
                    "使用者已於 GridTrader 撤單，意圖就此結束、不續掛"
                    if o.user_cancel_requested
                    # TW re-places ROD at 08:30; US keeps the intent and re-sends after the open when its trigger holds
                    else "未成交意圖次一交易日 08:30 自動續掛"
                    if self.market == "TW"  # type: ignore[attr-defined]
                    else "未成交意圖保留，次一交易日開盤後依條件自動重新送單"
                )
            ),
        }
        if roll:
            ev["intent_rolled"] = roll.get("compensation") or roll.get("item")
        self._emit("order_expired", ev)  # type: ignore[attr-defined]
        return ev

    def _run_session_closeout(self) -> list[dict[str, Any]]:
        """Final forced broker sync for DAY/ROD orders whose session closed; still-working ones -> `expired`."""
        if self._is_paper_broker() or not self.broker.is_healthy():  # type: ignore[attr-defined]
            return []
        now_utc = self._now_utc()
        cands = [
            o for o in self.db.list_open_orders()  # type: ignore[attr-defined]
            if o.status in WORKING_STATUSES and o.broker_order_id and self._order_session_closed(o, now_utc)
        ]
        if not cands:
            return []
        try:
            fresh = self.broker.sync_open_orders([o.broker_order_id for o in cands], force=True) or {}  # type: ignore[attr-defined]
        except TypeError:
            fresh = self.broker.sync_open_orders([o.broker_order_id for o in cands]) or {}  # type: ignore[attr-defined]
        except Exception:
            logger.exception("Session close-out final broker sync failed; will retry next tick")
            return []
        if not self.broker.is_healthy():  # type: ignore[attr-defined]
            return []
        events: list[dict[str, Any]] = []
        for o in cands:
            upd: Optional[BrokerOrderUpdate] = fresh.get(o.broker_order_id)
            if upd is None:
                continue  # vanished: no proof of "unfilled at close" -> handled by the anomaly path, never expired
            if (not self._owns_broker_account(upd, o)
                    or not evidence.owns(o, upd, require_day=upd.sdk_report, fallback_day=self._order_et_date(o))):
                continue  # A newer session may have reused the same broker ID.
            try:
                ev = self._process_single_order_update(upd)  # type: ignore[attr-defined]
                if ev:
                    events.append(ev)
            except Exception:
                logger.exception("Close-out settlement failed for %s", o.broker_order_id)
                continue
            cur = self.db.get_order_by_id(o.id)  # type: ignore[attr-defined]
            if cur is None or cur.status not in WORKING_STATUSES or not self._owns_broker_account(upd, cur):
                continue
            if upd.status in ("submitted", "partially_filled", "unknown"):
                events.append(self._expire_order_after_close(cur, upd.message or ""))
        return events

    def _closeout_on_cancel_request(self, rec: OrderRecord) -> Optional[tuple[bool, bool, bool, list[dict[str, Any]]]]:
        """After the close, cancelling a naturally dead DAY order is pointless: verify + expire instead."""
        if not rec.broker_order_id or rec.status not in WORKING_STATUSES or not self._order_session_closed(rec):
            return None
        evs = self._run_session_closeout()
        after = self.db.get_order_by_id(rec.id)  # type: ignore[attr-defined]
        if after is not None and after.status in ("expired", "cancelled"):
            return True, False, False, evs
        if after is not None and after.status == "filled":
            return False, False, False, evs
        return False, True, False, evs

    def _detect_intraday_vanish(self, o: OrderRecord, present: bool, same_session: bool) -> Optional[dict[str, Any]]:
        """A same-session working order missing from several healthy polls over 2+ minutes -> `needs_review`."""
        if present or not same_session or not o.broker_order_id or o.status not in WORKING_STATUSES:
            self._vanish_seen.pop(o.id, None)
            return None
        now_m = self._mono()
        first_m, cnt = self._vanish_seen.get(o.id, (now_m, 0))
        cnt += 1
        self._vanish_seen[o.id] = (first_m, cnt)
        if cnt < INTRADAY_VANISH_MIN_POLLS or (now_m - first_m) < INTRADAY_VANISH_MIN_SEC:
            return None
        self._vanish_seen.pop(o.id, None)
        with self.db.atomic():  # type: ignore[attr-defined]
            o.status = "needs_review"
            o.updated_at = utc_now_iso()
            o.note = f"{o.note} | 盤中券商委託清單異常消失（連續 {cnt} 次健康輪詢皆查無此單），轉待人工核對"
            self.db.save_order(o)  # type: ignore[attr-defined]
            self._set_bot_leg_status(o, "unknown")  # type: ignore[attr-defined]
        ev = {
            "event": "order_needs_review",
            "order": o.model_dump(),
            "reason": "盤中委託於券商清單異常消失，已鎖定批次待核對庫存與成交明細",
        }
        self._emit("order_needs_review", ev)  # type: ignore[attr-defined]
        return ev

    @staticmethod
    def _is_inactive_pending(upd: BrokerOrderUpdate) -> bool:
        return upd.status == "unknown" and getattr(upd, "status_detail", "") == ORDER_DETAIL_INACTIVE_PENDING

    # ---------------- (6) open facts beat the static calendar ----------------

    def _load_market_calendar_overlays(self) -> None:
        from .market_hours import set_dynamic_twse_calendar

        try:
            raw = self.db.get_config_kv(OBSERVED_CLOSURES_KV)  # type: ignore[attr-defined]
            for d_s in json.loads(raw) if raw else []:
                try:
                    register_observed_twse_closure(date.fromisoformat(str(d_s)))
                except ValueError:
                    continue
        except Exception:
            logger.debug("Observed TWSE closures not loaded")
        try:
            raw_cal = self.db.get_config_kv(TWSE_CALENDAR_KV)  # type: ignore[attr-defined]
            for y_s, rec in (json.loads(raw_cal) if raw_cal else {}).items():
                set_dynamic_twse_calendar(
                    int(y_s),
                    [date.fromisoformat(x) for x in rec.get("holidays", [])],
                    [date.fromisoformat(x) for x in rec.get("settlement_only", [])],
                )
        except Exception:
            logger.debug("Synced TWSE holiday schedule not loaded")

    def _tw_open_facts_applicable(self) -> bool:
        return bool(
            self.market == "TW"  # type: ignore[attr-defined]
            and not self._is_paper_broker()  # type: ignore[attr-defined]
            and callable(getattr(self.broker, "market_open_evidence", None))  # type: ignore[attr-defined]
        )

    def _apply_market_open_facts(self, sess: MarketSessionInfo) -> MarketSessionInfo:
        """Live TW: no order may fire until today's real open is confirmed (a typhoon day looks like RTH on paper).
        Wave 2 (B7): in the 08:30–09:00 pre-open auction a contract refreshed TODAY is the open evidence."""
        if getattr(sess, "is_preopen_auction", False) and sess.can_execute_rth_now and self._tw_open_facts_applicable():
            state = self._tw_open_states.get(sess.et_date_str)
            if state == "open":
                return sess
            evid: dict[str, Any] = {}
            if state != "closed":
                try:
                    evid = self.broker.market_open_evidence() or {}  # type: ignore[attr-defined]
                except Exception:
                    evid = {}
            if not evid.get("contract_fresh_today"):
                sess.can_execute_rth_now = False
                sess.label_zh = "台股盤前：等待今日合約更新確認開市（颱風假／臨時休市偵測中）"
            return sess
        if not sess.is_rth or not self._tw_open_facts_applicable():
            return sess
        if self._tw_open_states.get(sess.et_date_str) == "open":
            return sess
        sess.session = "rth_open_buffer"
        sess.is_open_buffer = True
        sess.can_execute_rth_now = False
        sess.label_zh = "台股等待開盤真實成交確認（颱風假／臨時休市偵測中）"
        return sess

    def _broker_healthy_for_open_facts(self) -> bool:
        try:
            return bool(self.broker.is_healthy())  # type: ignore[attr-defined]
        except Exception:
            return False

    def _probe_market_activity_throttled(self) -> Optional[bool]:
        """One heartbeat snapshot at most every 60 s: True = traded today, False = shows a prior day, None = n/a."""
        now_m = self._mono()
        if now_m - self._tw_open_probe_last_mono < 60.0:
            return None
        self._tw_open_probe_last_mono = now_m
        try:
            probe = getattr(self.broker, "probe_market_activity_today", None)  # type: ignore[attr-defined]
            return probe() if callable(probe) else None
        except Exception:
            return None

    def _update_tw_market_open_facts(self) -> list[dict[str, Any]]:
        """Red-team P0-1: deciding "closed" needs a HEALTHY broker and a snapshot that positively shows no trading
        today (a disconnected / restarting broker never closes a real trading day); and a day observed as closed is
        reverted the moment a real print / snapshot proves trading (also after a restart: the persisted closure
        is re-checked against the official schedule, not against itself)."""
        if not self._tw_open_facts_applicable():
            return []
        now_tw = self._now_utc().astimezone(TW_TZ)
        today = now_tw.date()
        key = today.isoformat()
        if not is_twse_scheduled_trading_day(today) or (now_tw.hour, now_tw.minute) < (9, 0):
            return []
        if self._tw_open_states.get(key) == "closed" or today in observed_twse_closures():
            return self._maybe_recover_tw_market_closure(today)
        if self._tw_open_states.get(key) == "open" or (now_tw.hour, now_tw.minute) >= (13, 30):
            return []
        if not self._broker_healthy_for_open_facts():
            return []  # disconnected / degraded / reconnecting: no evidence either way -> stay `pending`
        try:
            evid = self.broker.market_open_evidence() or {}  # type: ignore[attr-defined]
        except Exception:
            evid = {}
        snap_act: Optional[bool] = None
        if not evid.get("real_tick_after_open") and (now_tw.hour, now_tw.minute) >= (9, 1):
            snap_act = self._probe_market_activity_throttled()
        decision = decide_tw_market_open_state(
            now_tw,
            contract_fresh_today=bool(evid.get("contract_fresh_today")),
            real_tick_after_open=bool(evid.get("real_tick_after_open")),
            snapshot_today_activity=snap_act,
        )
        if decision == "open":
            self._tw_open_states[key] = "open"
            return []
        if decision == "closed" and self._broker_healthy_for_open_facts():
            why = "09:05 後券商連線正常、行情快照仍無任何今日成交" + (
                "且今日合約未更新" if not evid.get("contract_fresh_today") else ""
            )
            return self._register_tw_market_closure(today, why)
        return []

    def _maybe_recover_tw_market_closure(self, today: date) -> list[dict[str, Any]]:
        if not self._broker_healthy_for_open_facts():
            return []
        try:
            evid = self.broker.market_open_evidence() or {}  # type: ignore[attr-defined]
        except Exception:
            evid = {}
        if evid.get("real_tick_after_open"):
            return self._recover_tw_market_closure(today, "收到今日 09:00 後的真實成交（非模擬撮合）")
        if self._probe_market_activity_throttled() is True:
            return self._recover_tw_market_closure(today, "行情快照顯示今日已有成交量")
        return []

    def _persist_observed_closures(self) -> None:
        try:
            kept = sorted({d.isoformat() for d in observed_twse_closures()})[-120:]
            self.db.set_config_kv(OBSERVED_CLOSURES_KV, json.dumps(kept))  # type: ignore[attr-defined]
        except Exception:
            logger.exception("Failed persisting observed TWSE closures")

    def _register_tw_market_closure(self, day: date, why: str) -> list[dict[str, Any]]:
        self._tw_open_states[day.isoformat()] = "closed"
        register_observed_twse_closure(day)
        self._persist_observed_closures()
        try:
            mark = getattr(self.broker, "mark_market_closed_today", None)  # type: ignore[attr-defined]
            if callable(mark):
                mark()
        except Exception:
            pass
        rolled, next_day = self._roll_forward_queued_reservations(day)
        cancel_evs, n_cancel = self._cancel_working_orders_for_closure(day)
        ev = {
            "event": "market_closure_observed",
            "date": day.isoformat(),
            "rolled_count": rolled,
            "cancelled_orders": n_cancel,
            "next_trading_date": next_day,
            "reason": (
                f"偵測到台股 {day.isoformat()} 未實際開市（{why}，疑似颱風假／臨時休市），"
                f"已停止合約重抓、T+2 交割順延，並將 {rolled} 筆排隊預約單原封不動順延至 {next_day}"
                + (f"；今日 08:30 已送出的 {n_cancel} 筆在途掛單已請求撤銷（手動意圖同步順延，不重複下單）" if n_cancel else "")
            ),
        }
        self._emit("market_closure_observed", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return [ev, *cancel_evs]

    def _recover_tw_market_closure(self, day: date, why: str) -> list[dict[str, Any]]:
        """Red-team P0-1: the closure was observed by mistake (broker outage / restart): undo it completely."""
        key = day.isoformat()
        unregister_observed_twse_closure(day)
        self._tw_open_states[key] = "open"
        self._persist_observed_closures()
        try:
            clear = getattr(self.broker, "clear_market_closed_today", None)  # type: ignore[attr-defined]
            if callable(clear):
                clear()
        except Exception:
            pass
        restored = self._restore_reservations_rolled_by_closure(day)
        ev = {
            "event": "market_closure_recovered",
            "date": key,
            "restored_count": restored,
            "reason": (
                f"台股 {key} 實際有開市（{why}），已撤銷先前的臨時休市判定：交易日曆與 T+2 交割恢復，"
                f"{restored} 筆被順延的排隊預約單已改回今日執行"
            ),
        }
        self._emit("market_closure_recovered", ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return [ev]

    def _next_tw_trading_date(self, after: date) -> date:
        d = after + timedelta(days=1)
        while not is_twse_trading_day(d):
            d += timedelta(days=1)
        return d

    def _roll_forward_queued_reservations(self, closed_day: date) -> tuple[int, str]:
        nxt = self._next_tw_trading_date(closed_day)
        nxt_s = nxt.isoformat()
        cnt = 0
        rolled_ids: list[dict[str, str]] = []
        for st in ("queued", "resting_limit"):
            for c in self.db.list_compensation_orders(status=st):  # type: ignore[attr-defined]
                if c.target_et_date and c.target_et_date <= closed_day.isoformat():
                    rolled_ids.append({"id": c.id, "target": c.target_et_date, "scheduled": c.scheduled_open_tw})
                    c.target_et_date = nxt_s
                    c.scheduled_open_tw = f"{nxt:%m/%d} {tw_open_time(c.order_type, c.tif)}（休市順延）"
                    if c.rested_et_date and c.rested_et_date <= closed_day.isoformat():
                        c.rested_et_date = None
                        c.rested_during_real_rth = False
                    self.db.save_compensation_order(c)  # type: ignore[attr-defined]
                    cnt += 1
        if rolled_ids:
            try:
                key = f"{CLOSURE_ROLLED_KV_PREFIX}{closed_day.isoformat()}"
                prev = json.loads(self.db.get_kv(key) or "{}")  # type: ignore[attr-defined]
                rows = {r["id"]: r for r in (prev.get("rows") or []) if isinstance(r, dict) and r.get("id")}
                for r in rolled_ids:
                    rows.setdefault(r["id"], r)
                self.db.set_kv(key, json.dumps({"next": nxt_s, "rows": list(rows.values())}))  # type: ignore[attr-defined]
            except Exception:
                logger.exception("Failed recording reservations rolled by closure %s", closed_day)
        return cnt, nxt_s

    def _restore_reservations_rolled_by_closure(self, day: date) -> int:
        """Put the reservations a wrong closure rolled forward back on `day` (only those still queued for the date
        the closure moved them to). The 08:30 processor then sends them today."""
        key = f"{CLOSURE_ROLLED_KV_PREFIX}{day.isoformat()}"
        try:
            rec = json.loads(self.db.get_kv(key) or "{}")  # type: ignore[attr-defined]
        except Exception:
            rec = {}
        nxt = str(rec.get("next") or "")
        restored = 0
        for r in rec.get("rows") or []:
            try:
                c = self.db.get_compensation_order(str(r.get("id") or ""))  # type: ignore[attr-defined]
            except Exception:
                c = None
            if c is None or c.status not in ("queued", "resting_limit") or (nxt and c.target_et_date != nxt):
                continue
            c.target_et_date = day.isoformat()
            c.scheduled_open_tw = f"{day.strftime('%m/%d')} 盤中（撤銷誤判休市，今日恢復執行）"
            self.db.save_compensation_order(c)  # type: ignore[attr-defined]
            restored += 1
        try:
            self.db.set_kv(key, json.dumps({"next": nxt, "rows": [], "restored": restored}))  # type: ignore[attr-defined]
        except Exception:
            pass
        return restored

    def _cancel_working_orders_for_closure(self, day: date) -> tuple[list[dict[str, Any]], int]:
        """Red-team P2-1: on a confirmed closure, pull every order sent for that day (e.g. the 08:30 ROD wave) so a
        broker-side carry-over can never duplicate the orders the engine re-places on the next real trading day.
        Bot legs are re-placed automatically; a manual intent is re-queued for the next day first (no day consumed)."""
        events: list[dict[str, Any]] = []
        cnt = 0
        if self._is_paper_broker():  # type: ignore[attr-defined]
            return events, cnt
        for o in self.db.list_open_orders():  # type: ignore[attr-defined]
            if o.status not in ("submitted", "partially_filled") or not o.broker_order_id:
                continue
            if self._order_session_date(o) != day or o.leg_type == "custom_etf":
                continue
            try:
                if o.leg_type in ("spot", "manual_bot"):
                    # The manual intent is re-queued only once this order is TERMINAL (cancel confirmed / expired),
                    # so a failed cancel or a reverted closure can never produce a duplicate order.
                    o.closure_cancel_date = day.isoformat()
                    self.db.save_order(o)  # type: ignore[attr-defined]
                events.extend(self._request_cancel_order(o, f"台股 {day.isoformat()} 臨時休市，撤銷當日在途掛單")[3])  # type: ignore[attr-defined]
                cnt += 1
            except Exception:
                logger.exception("Closure cancel failed for %s", o.id)
        return events, cnt

    def _record_closure_roll(self, day: date, comp_id: str, prev_target: str, prev_scheduled: str, nxt_s: str) -> None:
        key = f"{CLOSURE_ROLLED_KV_PREFIX}{day.isoformat()}"
        try:
            prev = json.loads(self.db.get_kv(key) or "{}")  # type: ignore[attr-defined]
            rows = [r for r in (prev.get("rows") or []) if isinstance(r, dict) and r.get("id") != comp_id]
            rows.append({"id": comp_id, "target": prev_target, "scheduled": prev_scheduled})
            self.db.set_kv(key, json.dumps({"next": prev.get("next") or nxt_s, "rows": rows}))  # type: ignore[attr-defined]
        except Exception:
            logger.exception("Failed recording closure roll of %s", comp_id)

    def _roll_closure_cancelled_order(self, o: OrderRecord) -> Optional[dict[str, Any]]:
        """Red-team P2-1: a manual limit order the engine cancelled for an observed closure re-queues its unfilled
        remainder (same limit, same intent, no intent day consumed: a closure is not a real trading day). Target:
        the next real trading day — or the same day when the closure was meanwhile proven wrong and reverted."""
        rem = max(int(o.quantity) - int(o.filled_quantity or 0), 0)
        if (
            not o.closure_cancel_date or o.intent_closure_rolled or o.user_cancel_requested
            or rem <= 0 or o.order_type != "LMT" or o.leg_type not in ("spot", "manual_bot")
        ):
            return None
        try:
            day = date.fromisoformat(o.closure_cancel_date[:10])
        except ValueError:
            return None
        from ..models import QueuedCompensationOrder
        from .p1_intents import MANUAL_INTENT_MAX_DAYS

        now_tw = self._now_utc().astimezone(TW_TZ)
        still_closed = day in observed_twse_closures()
        if not still_closed and now_tw.date() == day and now_tw.time() < market_close_datetime("TW", day).time():
            target = day
        else:
            target = self._next_tw_trading_date(day)
        comp = self.db.get_compensation_order(o.comp_id) if o.comp_id else None  # type: ignore[attr-defined]
        intent_id = (comp.intent_id or comp.id) if comp is not None else f"intent-{o.id}"
        new_id = f"{intent_id}-c{day.strftime('%Y%m%d')}-{o.id}"
        if self.db.get_compensation_order(new_id) is None:  # type: ignore[attr-defined]
            base = comp or QueuedCompensationOrder(
                id=new_id, source="spot" if o.leg_type == "spot" else "bot", bot_id=o.bot_id, bot_name=o.bot_name,
                symbol=o.symbol, action=o.action, order_type="LMT", leg_type=o.leg_type,  # type: ignore[arg-type]
                quantity=rem, original_trigger_price=float(o.limit_price), tif=o.tif, reason="",
                intent_max_days=MANUAL_INTENT_MAX_DAYS, intent_origin_date=day.isoformat(),
            )
            sched = (f"{target:%m/%d} {tw_open_time(base.order_type, base.tif)}（休市順延）" if target != day
                     else f"{day:%m/%d} 盤中（撤銷誤判休市）")
            item = base.model_copy(update={
                "id": new_id,
                "intent_id": intent_id,
                "quantity": rem,
                "planned_exec_qty": None,
                "status": "queued",
                "target_et_date": target.isoformat(),
                "scheduled_open_tw": sched,
                "wait_code": "market_closed",
                "max_buy_limit_price": float(o.limit_price) if o.action == "BUY" else None,
                "min_sell_floor_price": float(o.limit_price) if o.action == "SELL" else None,
                "cap_mode": "fixed",
                "rested_et_date": None,
                "rested_during_real_rth": False,
                "next_retry_at": None,
                "retry_count": 0,
                "rolled_order_ids": [o.id],
                "reason": (
                    f"台股 {day.isoformat()} 臨時休市：手動{'買進' if o.action == 'BUY' else '賣出'}限價 "  # type: ignore[attr-defined]
                    f"{self._cur()}{float(o.limit_price):,.2f} 剩 {rem:,} 股原封不動順延至 {target.isoformat()}"  # type: ignore[attr-defined]
                ),
                "resolution_note": "",
                "created_at": utc_now_iso(),
                "resolved_at": None,
            })
            self.db.save_compensation_order(item)  # type: ignore[attr-defined]
            if target != day:
                self._record_closure_roll(day, new_id, day.isoformat(), "", target.isoformat())
        o.intent_closure_rolled = new_id
        self.db.save_order(o)  # type: ignore[attr-defined]
        rolled_row = self.db.get_compensation_order(new_id)  # type: ignore[attr-defined]
        ev = {
            "event": "manual_intent_rolled",
            "compensation": rolled_row.model_dump() if rolled_row is not None else {"id": new_id},
            "symbol": o.symbol,
            "reason": f"台股 {day.isoformat()} 臨時休市撤單：手動委託剩 {rem:,} 股順延至 {target.isoformat()}",
        }
        self._emit("manual_intent_rolled", ev)  # type: ignore[attr-defined]
        return ev

    def _reservation_target_closed(self, target: Optional[str]) -> bool:
        if not target or self.market != "TW":  # type: ignore[attr-defined]
            return False
        try:
            return date.fromisoformat(target) in observed_twse_closures()
        except ValueError:
            return False

    # ---------------- (1) P0-4 CA expiry & maintenance silence ----------------

    def _maybe_emit_ca_expiry_warning(self) -> list[dict[str, Any]]:
        if self._is_paper_broker():  # type: ignore[attr-defined]
            return []
        try:
            st = self.broker.get_status()  # type: ignore[attr-defined]
        except Exception:
            return []
        if not getattr(st, "ca_expiry_warning", False):
            return []
        expired = bool(getattr(st, "ca_expired", False))
        now_tw = self._now_utc().astimezone(TW_TZ)
        key = f"{'exp' if expired else 'warn'}:{now_tw.date().isoformat()}:{now_tw.hour // 6 if expired else 0}"
        if key == self._ca_warn_last_key:
            return []
        self._ca_warn_last_key = key
        days = getattr(st, "ca_days_left", None)
        exp_at = getattr(st, "ca_expire_at", None) or "未知"
        ev = {
            "event": "ca_expired_alert" if expired else "ca_expiry_warning",
            "ca_expire_at": exp_at,
            "ca_days_left": days,
            "reason": (
                f"永豐 CA 憑證已過期（{exp_at}），所有委託（含停利出場）都無法送出，請立即至永豐更新憑證並重新連線！"
                if expired
                else f"永豐 CA 憑證將於 {exp_at} 到期（剩 {days} 天），請於 30 天內至永豐更新，避免自動交易中斷"
            ),
        }
        self._emit(ev["event"], ev)  # type: ignore[attr-defined]
        self._push_notifications([ev])  # type: ignore[attr-defined]
        return [ev]

    @staticmethod
    def _in_broker_maintenance_window() -> bool:
        return is_sinopac_maintenance_window()

    def _reject_label(self, category: str) -> str:
        return reject_label_zh(category, self.market)  # type: ignore[attr-defined]

    @staticmethod
    def _classify(message: str, error_code: str = "") -> str:
        return classify_rejection(message, error_code)
