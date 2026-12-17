"""Wide-Grid & Core DCA Strategy Engine with direct auto-execution, trailing stop, and profit skimming."""

from __future__ import annotations

import json
import logging
import math
import os
import re
import sqlite3
import threading
import time
import uuid
from concurrent.futures import ThreadPoolExecutor, wait as cf_wait
from contextlib import contextmanager
from datetime import date, datetime, timedelta, timezone
from decimal import Decimal
from pathlib import Path
from typing import Any, Callable, Literal, Optional

logger = logging.getLogger(__name__)

from ..brokers.base import (
    fresh_us_source,
    fresh_tw_source,
    BrokerAccountBalance,
    BrokerAdapter,
    BrokerOrderRequest,
    BrokerOrderResult,
    BrokerOrderUpdate,
    is_quote_valuation_stale,
)
from ..brokers.ibkr_stub import IBKRStubBroker
from ..brokers.paper import (
    MarketDataProvider,
    PaperBroker,
    TW_WATCHLIST_CATALOG,
    WATCHLIST_CATALOG,
)
from ..brokers.free_market_data import range_key_to_start_date
from ..brokers.shioaji_tw import ShioajiTWBroker
from ..brokers.shioaji_us import ShioajiUSBroker
from ..database import (
    CorruptRowError,
    DEFAULT_ACCOUNT_LABELS,
    Database,
    LIVE_ACCOUNT_IDS,
    PAPER_ACCOUNT_IDS,
    RESERVED_ORDER_STATUSES,
    SHIOAJI_ACCOUNT_IDS,
    SHIOAJI_SIM_ACCOUNT_IDS,
    SIMULATION_ACCOUNT_IDS,
    TW_ACCOUNT_IDS,
    account_currency,
    account_market,
    is_pools_unconfirmed,
    utc_now_iso,
)
from ..models import (
    AppSettings,
    BotConfig,
    BrokerType,
    CashflowEntry,
    CreateBotRequest,
    CreateCustomETFRequest,
    CurrencyType,
    CustomETF,
    CustomETFConstituent,
    FeeBreakdown,
    KBar,
    ManualPosition,
    ManualRealizedPnLEntry,
    MarketType,
    OrderRecord,
    PoolAllocation,
    PoolPatchRequest,
    PreviewBotRequest,
    QueuedCompensationOrder,
    Quote,
    SpotOrderRequest,
    TifType,
    TradeCustomETFRequest,
    UpdateBotRequest,
    UpdateCustomETFRequest,
    WatchlistItem,
)
from .calculator import (
    allocate,
    cents,
    incremental_fee,
    cumulative_skim,
    ledger_number,
    decimal_amount,
    gross_after_sale,
    held_gross,
    TW_MAX_COMMON_SHARES_PER_ORDER,
    TW_STATUTORY_FEE_RATE,
    compute_order_fees,
    compute_profit_skim,
    compute_tp_tiers,
    compute_tranche_plan,
    compute_tw_order_fees,
    tw_sale_tax,
    estimate_preview,
    is_tw_bond_etf,
    is_tw_etf,
    is_valid_tw_order_qty,
    optimize_tw_order_legs,
    split_tw_common_odd,
    round_tw_price,
    snap_tw_order_qty,
    tranche_plan_untradable_reason,
)
from .etf_themes import (
    BIPARTISAN_ETF_THEMES,
    BIPARTISAN_THEMES_BY_ID,
    ETF_CONSTITUENT_FALLBACK_QUOTES,
    TW_ETF_CONSTITUENT_FALLBACK_QUOTES,
    TW_ETF_THEMES,
    TW_ETF_THEMES_BY_ID,
)
from .market_hours import (
    ET_TZ,
    MarketSessionInfo,
    TW_TZ,
    effective_market_et_date_for_session,
    effective_market_tw_date_from_iso,
    get_market_session,
    get_us_market_session,
    is_tw_equity_fill_unsettled,
    is_us_equity_fill_unsettled,
    quote_trade_et_date_from_iso,
    target_trading_date_for_session,
)
from .etf_bot import CustomETFBotMixin
from .fill_accounting import InconsistentFill, prior_fill_targets, within_limit
from .price_correction import PriceCorrectionMixin, UsBuyBook
from . import order_review as review
from .p0_guards import P0GuardsMixin
from .p1_intents import MANUAL_INTENT_MAX_DAYS, MKT_OPEN_SLIP_LADDER_PCT, P1IntentsMixin
from . import order_evidence as evidence, spot_receipt, spot_replay, etf_execution, tw_settlement
from .reject_classifier import classify_rejection, is_counting_rejection
from .order_guards import (  # noqa: F401  (re-exported for callers and tests)
    MutationCancelledError,
    _InsufficientFundsBlockedOrder,
    _KillSwitchBlockedOrder,
    _mutation_ctx,
    check_mutation_cancelled,
    mark_broker_entered,
    run_with_mutation_context,
)


def _utc_now() -> datetime:
    """Return current UTC datetime (module helper for deterministic settlement-window testing)."""
    return datetime.now(timezone.utc)


class _DispositionReserveFailed(ValueError):
    """Red-team P1-5: a TW disposition-stock SELL could not reserve stock (圈券) -> nothing was sent to the broker."""


class StrategyEngine(P0GuardsMixin, P1IntentsMixin, CustomETFBotMixin, PriceCorrectionMixin):
    def __init__(
        self,
        db: Database,
        market_data: MarketDataProvider,
        on_event: Optional[Callable[[dict[str, Any]], None]] = None,
        on_notify_events: Optional[Callable[[list[dict[str, Any]]], None]] = None,
        auto_connect: bool = True,
    ) -> None:
        self.db = db
        self.market_data = market_data
        # R3-P2-1: Auto-wire persistent SQLite stock split store if not already attached (e.g. standalone engine/tests)
        if self.market_data._split_store is None:
            self.market_data.set_split_store(self.db)
        self.on_event = on_event
        self.on_notify_events = on_notify_events
        self._engine_lock = threading.RLock()
        self._order_sync_lock = self._engine_lock
        self._last_broker_unhealthy_alert_mono: float = 0.0
        self._broker_was_unhealthy: bool = False
        self._last_cancel_alert_mono: dict[str, float] = {}
        self._broker_generation: int = 0
        # P1-2 / P1-1 (Round 4): In-memory emergency kill latch + monotonic kill epoch (nanosecond RAM-only lock!)
        self._emergency_kill_latch: bool = False
        self._kill_epoch: int = self.db.kill_switch_generation()
        self._kill_state_lock = threading.Lock()
        self._restore_kill_latch_from_marker_if_present()
        self._alerted_corrupt_bot_ids: set[str] = set()
        self._alerted_corrupt_etf_ids: set[str] = set()
        self._alerted_corrupt_manual_symbols: set[str] = set()
        # Per-bot evaluation fault isolation & auto-recovery tracking
        self._bot_eval_error_counts: dict[str, int] = {}
        self._bot_eval_alert_active: dict[str, bool] = {}
        self._bot_eval_last_alert_mono: dict[str, float] = {}
        self._last_eval_stage_errors: list[str] = []
        # P3-1: Track held bots whose RTH quote stays untradable (e.g. halted / pre-open / stale)
        self._untradable_rth_since: dict[str, float] = {}
        self._untradable_rth_last_alert: dict[str, float] = {}
        # Anti-default live buying-power hard gate cache & self-recovery alert tracking
        self._bal_cache_lock = threading.RLock()
        self._bal_cache_gen: int = 0
        self._live_balance_cache: Optional[tuple[float, BrokerAccountBalance]] = None
        self._live_balance_unverified_cache: Optional[BrokerAccountBalance] = None
        self._live_balance_cache_ttl_sec: float = 30.0
        self._live_balance_fail_until_mono: float = 0.0
        self._live_balance_fail_ttl_sec: float = 10.0
        self._last_observed_broker_avail: Optional[float] = None
        self._last_observed_broker_earmark: Optional[float] = None
        # order_id -> {"est_gross": float, "est_net": float, "remaining_qty": int, "submit_mono": float, "recorded_at_avail": Optional[float], "closed_pending_drop": bool}
        self._post_bal_snap_buy_orders: dict[str, dict[str, Any]] = {}
        self._last_cash_block_alert_mono: dict[str, float] = {}
        self._last_cash_recovery_alert_mono: float = 0.0
        self._last_held_valuation_refresh_mono: float = 0.0
        self._pending_cash_recovery_event: Optional[dict[str, Any]] = None
        # sym_key -> (required_net_usd, block_code, updated_monotonic_ts)
        self._blocked_buy_requirements: dict[str, tuple[float, str, float]] = {}
        # sym_key -> (required_net_usd, block_code, updated_monotonic_ts, reason) for per-order InsufficientCash
        self._insufficient_buy_requirements: dict[str, tuple[float, str, float, str]] = {}
        self._cash_block_active: bool = False
        self._cash_block_alert_notified: bool = False
        self._last_cash_block_reason: str = ""
        # P2-2 (Round 8): In-memory queue of pre-submit blocked orders whose immediate DB rollback
        # failed (e.g., long SQLite lock). Retried on every tick under `_engine_lock`; intentionally
        # NOT persisted across server restarts (post-restart `pending_submit` stays cautious).
        self._unsent_rollback_queue: dict[str, dict[str, Any]] = {}
        self._last_reconciliation: dict[str, Any] = self._default_reconciliation()
        self._init_p0_state()
        self._init_p1_state()
        settings = self.db.get_settings()
        if self.db.fixed_mode is None:
            self.db.set_active_mode(settings.broker_type)
            settings = self.db.get_settings()
        if settings.broker_type not in PAPER_ACCOUNT_IDS and self.market_data.allow_overrides:
            self.market_data.clear_all_overrides()
        self.broker: BrokerAdapter = self._build_broker(settings)
        self.broker.set_order_callback(self._handle_broker_order_callback)
        self.broker.set_sync_trigger(self._on_async_broker_sync)
        if auto_connect or settings.broker_type in PAPER_ACCOUNT_IDS:
            self.broker.connect()

    @property
    def market(self) -> MarketType:
        return account_market(self.db.active_mode)

    @property
    def currency(self) -> CurrencyType:
        return account_currency(self.db.active_mode)

    def _cur(self) -> str:
        """Price/amount prefix for every user-facing string: `NT$` on TW accounts, `$` on US accounts."""
        return "NT$" if self.currency == "TWD" else "$"

    def _pool_zh(self) -> str:
        """The cash pool in user-facing text: simulated cash (paper / broker simulation) is never a real 交割戶."""
        return "模擬交割戶" if self._uses_simulated_cash() else "交割戶"

    def _broker_zh(self) -> str:
        """Who fills or rejects an order in user-facing text: paper fills are a local simulation, never a broker."""
        return "模擬撮合" if self._is_paper_broker() else "券商"

    def _strict_acct_zh(self) -> str:
        """How a safety refusal names this account ("{x}禁止送單"): SinoPac simulation is not 實盤, paper needs no tag."""
        mode = self.db.active_mode
        if mode in PAPER_ACCOUNT_IDS:
            return ""
        return "券商模擬盤" if mode in SIMULATION_ACCOUNT_IDS else "實盤"

    def _overdraft_check_zh(self) -> str:
        """What to check after the local cash pool goes negative: simulated cash has no broker settlement money."""
        return "請核對模擬資金池（可於錢包調整模擬資金）。" if self._uses_simulated_cash() else "請立即核對券商交割款。"

    def _broker_check_hint(self) -> str:
        """Where to double-check an ambiguous order: the SinoPac app exists only for real SinoPac accounts."""
        return "歷史委託與永豐大戶投 App" if self.db.active_mode in LIVE_ACCOUNT_IDS else "歷史委託"

    def _is_paper_broker(self) -> bool:
        return self.broker.broker_type in PAPER_ACCOUNT_IDS

    def _session_order_identity(self):
        mode = self.db.active_mode
        if mode in LIVE_ACCOUNT_IDS and self.broker.broker_type != mode:
            return None
        get_identity = getattr(self.broker, "order_account_identity", None)
        return get_identity() if callable(get_identity) else None

    def _uses_simulated_cash(self) -> bool:
        """True when the local pools ARE the account's money (paper + Shioaji simulation).
        Shioaji simulation balance endpoints return 0, garbage or nothing, so they are never consulted.
        Requires BOTH ledger and broker to be simulation: any mismatch keeps the strict live guards.
        """
        return (
            self.db.active_mode in SIMULATION_ACCOUNT_IDS
            and self.broker.broker_type in SIMULATION_ACCOUNT_IDS
        )

    def _is_paper_mode(self) -> bool:
        return self.db.active_mode in PAPER_ACCOUNT_IDS

    def _default_tif(self) -> TifType:
        return "ROD" if self.market == "TW" else "DAY"

    def _normalize_tif_for_market(self, tif: str) -> TifType:
        clean = (tif or "").upper().strip()
        if self.market == "TW":
            if clean in ("ROD", "IOC", "FOK"):
                return clean  # type: ignore[return-value]
            if clean == "DAY" or not clean:
                return "ROD"
            raise ValueError("台股不支援 ATC（收盤價）委託，請改用 ROD / IOC / FOK")
        if clean in ("IOC", "FOK"):
            raise ValueError("美股不支援 IOC / FOK 委託（僅支援 DAY 或 ATC），系統不會自動改單，請改選支援的時效條件")
        if clean in ("DAY", "ATC"):
            return clean  # type: ignore[return-value]
        return "DAY"

    def _check_tw_immediate_tif(self, tif, quantity, session):
        if self.market == "TW" and tif in ("IOC", "FOK") and (
            quantity % 1000 or getattr(session, "is_closing_auction", False)
        ):
            raise ValueError("台股零股、整零混合委託及收盤集合競價不支援 IOC／FOK，請改選 ROD，或於盤中以整股委託 LMT／MKT。")

    def _validate_symbol_for_market(self, symbol: str) -> str:
        """P1-13: Prevent US tickers on TW accounts (which would 'fill' at NT$100 fallback) and TW numeric codes on US accounts."""
        sym = (symbol or "").upper().strip()
        if not sym:
            raise ValueError("標的代號不可為空")
        if self.market == "TW":
            clean = sym[:-4] if sym.endswith(".TWO") else (sym[:-3] if sym.endswith(".TW") else sym)
            if not re.match(r"^\d{4,6}[A-Z]?$", clean):
                raise ValueError(
                    f"台股帳號不支援非台股代號「{sym}」，請輸入 4~6 碼台股／ETF 代號（如 2330、0050、00878、00679B）"
                )
            return clean
        if re.match(r"^\d{4,6}[A-Z]?(\.TW|\.TWO)?$", sym):
            raise ValueError(
                f"美股帳號不支援台股數字代號「{sym}」，請切換至台股帳號或輸入美股代號（如 SMH、NVDA、TSM）"
            )
        return sym

    def _get_tw_price_limits(self, symbol: str) -> tuple[Optional[float], Optional[float]]:
        if self.market != "TW" or not symbol or not hasattr(self.broker, "get_price_limits"):
            return (None, None)
        try:
            return self.broker.get_price_limits(symbol)  # type: ignore[attr-defined]
        except Exception:
            return (None, None)

    def _round_market_price(
        self,
        price: float,
        symbol: str = "",
        direction: Literal["nearest", "down", "up"] = "nearest",
        *,
        clamp_limits: bool = True,
        clamp_action: Optional[Literal["BUY", "SELL"]] = None,
    ) -> float:
        """Round price to a strictly valid market tick.
        P0-1: When `clamp_limits=True` and `clamp_action` is specified, clamps ONLY in the safe direction
        (BUY down to limit_up; SELL up to limit_down) — NEVER raising a low BUY or lowering a high SELL!
        """
        if self.market == "TW":
            ld: Optional[float] = None
            lu: Optional[float] = None
            if clamp_limits and symbol:
                ld, lu = self._get_tw_price_limits(symbol)
            return round_tw_price(
                price,
                symbol,
                direction,
                limit_down=ld,
                limit_up=lu,
                clamp_action=clamp_action,
            )
        return round(float(price), 2)

    def _tw_mkt_buy_reserve_price(self, symbol: str, ref_price: float) -> float:
        """P1-5 / P0-7: Cash reservation for an in-session Taiwan MKT BUY = today's CONTRACT limit_up only.
        No hardcoded "reference x 1.10" guess: without a trusted daily band (no-limit / leveraged ETF, stale contract)
        a market BUY cannot be safely reserved -> 0.0 (callers fail closed and ask for a limit order)."""
        _ = ref_price
        _, lu = self._get_tw_price_limits(symbol)
        if lu and lu > 0:
            return round_tw_price(lu, symbol, "down")
        return 0.0

    def _queued_mkt_buy_reserve_price(self, symbol: str, ref_price: float, slippage_pct: float = 0.3) -> float:
        """Off-hours queued MKT BUY executes at the open as a LIMIT bounded by its own gap-chase guard, so the
        reservation is that bound (close x (1 + max chase) x (1 + slippage)) — no assumed daily price band."""
        if ref_price <= 0:
            return 0.0
        chase = float(self.db.get_settings().max_buy_gap_chase_pct)
        return self._round_market_price(
            ref_price * (1.0 + chase / 100.0) * (1.0 + slippage_pct / 100.0), symbol, "up", clamp_limits=False
        )

    def _snap_order_qty_for_market(self, qty: int) -> int:
        if self.market == "TW":
            return snap_tw_order_qty(qty)
        return max(int(qty), 0)

    def _optimize_tw_legs(
        self,
        action: str,
        quantity: int,
        unit_price: float,
        symbol: str = "",
        *,
        order_type: Literal["LMT", "MKT"] = "LMT",
        tif: str = "ROD",
    ) -> dict[str, Any]:
        """Return minimum-cost Taiwan Common/IntradayOdd leg plan (for US returns 1 pass-through leg)."""
        act_lit: Literal["BUY", "SELL"] = "BUY" if action == "BUY" else "SELL"
        if self.market != "TW":
            return {
                "legs": [{"quantity": int(quantity), "order_lot": "US"}],
                "strategy": "us_single",
                "strategy_label_zh": "",
                "saved_fee_twd": 0.0,
            }
        settings = self.db.get_settings()
        return optimize_tw_order_legs(
            action=act_lit,
            quantity=int(quantity),
            unit_price=float(unit_price),
            symbol=symbol,
            tw_fee_discount=settings.tw_fee_discount,
            tw_odd_lot_min_fee_twd=settings.tw_odd_lot_min_fee_twd,
            tw_common_lot_min_fee_twd=settings.tw_common_lot_min_fee_twd,
            tw_stock_tax_rate_pct=settings.tw_stock_tax_rate_pct,
            tw_etf_tax_rate_pct=settings.tw_etf_tax_rate_pct,
            order_type=order_type,
            tif=tif,
        )

    def _first_optimal_leg_qty(
        self,
        action: str,
        quantity: int,
        unit_price: float,
        symbol: str = "",
        *,
        prefer_fast_exit: bool = False,
    ) -> int:
        """For sequential single-order bot tranches/tiers, return leg 0 of the TW execution plan.
        P1-2: When `prefer_fast_exit=True` (Tier 3 trailing stop), send the liquid Common block first
        (up to 499 lots) + at most 1 odd remainder instead of micro-splitting across 5 sequential odd lots!
        """
        q = max(int(quantity), 0)
        if q <= 0 or self.market != "TW":
            return q
        if prefer_fast_exit:
            if q >= 1000:
                return min((q // 1000) * 1000, TW_MAX_COMMON_SHARES_PER_ORDER)
            return q
        plan = self._optimize_tw_legs(action, q, max(float(unit_price), 0.01), symbol, order_type="LMT", tif="ROD")
        legs = plan.get("legs") or []
        return int(legs[0]["quantity"]) if legs else snap_tw_order_qty(q)

    def _open_buy_orders_for_tranche(
        self,
        bot_id: str,
        tranche_index: int,
        cycle_count: Optional[int],
        *,
        exclude_order_id: Optional[str] = None,
    ) -> list[OrderRecord]:
        """P0-2 & Round 2 P1-B: Return ALL reserved BUY orders (including `needs_review`!)
        belonging to the exact `(bot_id, tranche_index, cycle)` so resolving one leg NEVER unlocks a tranche
        while a sibling order is still open or awaiting manual review.
        """
        out: list[OrderRecord] = []
        for o in self.db.list_reserved_orders():
            if exclude_order_id and o.id == exclude_order_id:
                continue
            if o.bot_id != bot_id or o.action != "BUY" or o.leg_type != "tranche" or o.leg_index != tranche_index:
                continue
            if cycle_count is not None and o.cycle_count is not None and o.cycle_count != cycle_count:
                continue
            out.append(o)
        return out

    def _remaining_tranche_shares(
        self,
        bot: BotConfig,
        tranche,
        *,
        exclude_order_id: Optional[str] = None,
    ) -> int:
        """P0-2: Remaining BUY shares for a tranche deducting BOTH filled shares AND open sibling BUY orders."""
        sibs = self._open_buy_orders_for_tranche(
            bot.id, tranche.index, bot.cycle_count, exclude_order_id=exclude_order_id
        )
        open_unfilled = sum(max(int(o.quantity) - int(o.filled_quantity or 0), 0) for o in sibs)
        return max(int(tranche.planned_shares) - int(tranche.filled_shares) - open_unfilled, 0)

    def _effective_buy_fee_rate(self, settings: AppSettings) -> float:
        if self.market == "TW":
            return TW_STATUTORY_FEE_RATE * max(min(float(settings.tw_fee_discount), 1.0), 0.0)
        return max(float(settings.fee_rate_pct), 0.0) / 100.0

    def _effective_roundtrip_cost_rate(self, settings: AppSettings, symbol: str = "") -> float:
        """P3-3: Full round-trip cost rate (buy comm + sell comm + TW sell securities transaction tax)."""
        buy_r = self._effective_buy_fee_rate(settings)
        if self.market != "TW":
            return 2.0 * buy_r
        if is_tw_bond_etf(symbol):
            tax_r = 0.0
        elif is_tw_etf(symbol):
            tax_r = max(float(settings.tw_etf_tax_rate_pct), 0.0) / 100.0
        else:
            tax_r = max(float(settings.tw_stock_tax_rate_pct), 0.0) / 100.0
        return (2.0 * buy_r) + tax_r

    def set_emergency_kill_latch(self, enabled: bool) -> int:
        """P1-2 / P1-1 (Round 4): Immediately engage or release the in-memory emergency kill latch under
        a nanosecond memory-only lock (`_kill_state_lock` — NEVER held across SQLite I/O!), incrementing
        monotonic `_kill_epoch` on every kill engagement so a concurrent release can NEVER erase a newer kill!
        """
        with self._kill_state_lock:
            if enabled:
                self._emergency_kill_latch = True
                self._kill_epoch += 1
            else:
                self._emergency_kill_latch = False
            return self._kill_epoch

    def _kill_latch_marker_path(self) -> Optional[Path]:
        """R2-P2-2: Fallback disk marker path for an engaged emergency kill latch when SQLite is unwritable."""
        if getattr(self.db, "_is_memory", False):
            return None
        try:
            mode = str(self.db.fixed_mode or self.db.active_mode or "paper")
            return self.db.config_db_path.parent / f".emergency_kill_latch_{mode}.flag"
        except Exception:
            return None

    def write_kill_latch_marker(self) -> bool:
        """Persist fallback kill-latch marker file with fsync so a supervised restart NEVER erases an active kill!"""
        marker = self._kill_latch_marker_path()
        if marker is None:
            return False
        try:
            marker.parent.mkdir(parents=True, exist_ok=True)
            with open(marker, "w", encoding="utf-8") as fh:
                fh.write(f"kill_switch=1\nts={utc_now_iso()}\n")
                fh.flush()
                os.fsync(fh.fileno())
            return True
        except Exception:
            logger.exception("Failed writing fallback kill-latch marker file %s", marker)
            return False

    def _clear_kill_latch_marker(self) -> None:
        marker = self._kill_latch_marker_path()
        if marker is None:
            return
        try:
            if marker.exists():
                marker.unlink()
        except Exception:
            logger.warning("Failed removing kill-latch marker file %s", marker)

    def _restore_kill_latch_from_marker_if_present(self) -> None:
        """On startup, re-engage kill latch immediately if a pre-restart marker file exists."""
        marker = self._kill_latch_marker_path()
        if marker is None or not marker.exists():
            return
        with self._kill_state_lock:
            self._emergency_kill_latch = True
            self._kill_epoch = max(1, self._kill_epoch)
        logger.critical(
            "Detected fallback emergency kill-latch marker %s on startup — keeping kill switch ENGAGED!",
            marker,
        )
        try:
            self.db.persist_kill_switch(True, self._kill_epoch)
            if self.db.get_kill_switch_flag():
                self._clear_kill_latch_marker()
        except Exception:
            logger.exception("Could not yet migrate kill-latch marker to SQLite; retaining marker & in-memory latch")

    def ensure_kill_latch_persisted(self) -> tuple[bool, bool, Optional[str]]:
        """P1-1 / P2-2: If in-memory kill latch is engaged, persist `kill_switch=True` to DB AND verify
        read-back confirms `True` before reporting success! If a concurrent release overwrote `False`
        while the latch remained engaged, immediately rewrite `True` and re-verify!
        Returns `(persisted_ok, newly_persisted, error_msg)`.
        """
        with self._kill_state_lock:
            if not self._emergency_kill_latch:
                return True, False, None
        try:
            already_true = bool(self.db.get_kill_switch_flag())
            if not already_true or self.db.kill_switch_generation() < self._kill_epoch:
                self.db.persist_kill_switch(True, self._kill_epoch)
            confirmed = bool(self.db.get_kill_switch_flag())
            with self._kill_state_lock:
                still_latched = self._emergency_kill_latch
            if still_latched and not confirmed:
                # A concurrent release wrote False right after our write -> re-persist True!
                self.db.persist_kill_switch(True, self._kill_epoch)
                confirmed = bool(self.db.get_kill_switch_flag())
            if still_latched and not confirmed:
                return False, False, "寫入急停旗標後回讀驗證仍為 False"
            self._clear_kill_latch_marker()
            return True, (not already_true and confirmed), None
        except Exception as exc:
            return False, False, str(exc)

    def release_kill_switch_atomic(self) -> None:
        """P1-1 (Round 4): Snapshot `_kill_epoch` before DB write; perform DB write OUTSIDE `_kill_state_lock`
        so a concurrent kill NEVER stalls; then clear `_emergency_kill_latch` ONLY if `_kill_epoch` has NOT
        changed! If a concurrent kill happened mid-write, keep latch engaged, write `True` back, and raise!
        """
        with self._kill_state_lock:
            epoch_before = self._kill_epoch
        generation = self.db.persist_kill_switch(False, epoch_before)
        with self._kill_state_lock:
            if self._kill_epoch != epoch_before:
                self._emergency_kill_latch = True
                raced = True
            else:
                self._kill_epoch = generation
                self._emergency_kill_latch = False
                raced = False
        if raced:
            try:
                self.db.persist_kill_switch(True, self._kill_epoch)
            except Exception:
                logger.exception("Failed restoring kill_switch=True after concurrent kill-during-release")
            raise ValueError("解除急停過程中偵測到新的緊急急停指令，已優先維持急停鎖定！")
        self._clear_kill_latch_marker()

    def is_kill_switch_active(self, settings: Optional[AppSettings] = None) -> bool:
        """P1-2 / P1-3: True if EITHER in-memory emergency kill latch OR persisted DB kill_switch is active."""
        with self._kill_state_lock:
            if self._emergency_kill_latch:
                return True
        if settings is not None:
            if bool(settings.kill_switch):
                return True
        try:
            return bool(self.db.get_kill_switch_flag())
        except Exception:
            if settings is not None:
                return bool(settings.kill_switch)
            # Fail CLOSED if kill-switch state cannot be verified!
            return True

    def _submit_order(
        self,
        req: BrokerOrderRequest,
        *,
        order_id: Optional[str] = None,
        split_day: str = "",
        orig_order_type: Optional[str] = None,
        exclude_comp_id: Optional[str] = None,
        exclude_comp_ids: Optional[set[str]] = None,
        exclude_staged_bot_leg: Optional[tuple[str, int]] = None,
    ) -> Any:
        """P0-1 (Round 4) / P1-3 / P2-1 (Round 8) + Anti-Default Hard Gate:
        Single universal choke point for ALL broker order submissions.
        1) Fast non-blocking check of HTTP timeout & in-memory kill latch.
        2) Read persisted DB `kill_switch` flag (fail-closed if DB cannot be verified).
        3) For ALL BUY orders: enforce conservative anti-default buying-power hard gate
           (`min(local_free, live_broker_avail, live_broker_total)` + optional buffer + deficit guard;
           fail-closed on live broker if USD balance API cannot be verified). NEVER blocks SELL orders!
        4) Final non-blocking re-check of HTTP timeout & in-memory kill latch immediately before `place_order(req)`.
        """
        check_mutation_cancelled("pre-broker-submit-fast")
        with self._kill_state_lock:
            if self._emergency_kill_latch:
                raise _KillSwitchBlockedOrder("緊急急停已啟動，送單前最終閘門已攔截委託")
        if self.is_kill_switch_active():
            raise _KillSwitchBlockedOrder("緊急急停已啟動，送單前最終閘門已攔截委託")

        # Anti-default universal BUY hard gate (NEVER blocks SELL / take-profit / trailing-stop exits!)
        # P1-4: Wrap ENTIRE pre-broker-submit BUY gate so ANY unexpected error (e.g. SQLite lock)
        # converts into `_InsufficientFundsBlockedOrder(block_code="balance_unavailable")` and rolls back cleanly!
        buy_gate_snap_avail: Optional[float] = None
        buy_gate_snap_earmark: Optional[float] = None
        buy_gate_est_gross: float = 0.0
        buy_gate_est_net: float = 0.0
        if req.action == "BUY":
            try:
                eff_price = float(req.limit_price or 0.0)
                if req.order_type == "MKT" or eff_price <= 0:
                    try:
                        q_mkt = self.broker.get_quote(req.symbol)
                        ref_p = float(q_mkt.price or 0.0)
                    except Exception:
                        ref_p = 0.0
                    # P1-5: TW MKT BUY can fill up to daily limit_up (~+10%); reserve cash at limit_up!
                    if self.market == "TW" and req.order_type == "MKT":
                        eff_price = self._tw_mkt_buy_reserve_price(req.symbol, ref_p)
                    else:
                        eff_price = ref_p
                if eff_price <= 0:
                    raise _InsufficientFundsBlockedOrder(
                        f"防違約安全閘門：無法確認 {req.symbol} 買進價格，禁止送出買單",
                        block_code="insufficient_cash",
                    )
                _, _, other_open_buy_gross = self._get_buy_reservations(
                    exclude_order_id=order_id,
                    exclude_comp_id=exclude_comp_id,
                    exclude_comp_ids=exclude_comp_ids,
                    exclude_staged_bot_leg=exclude_staged_bot_leg,
                )
                tw_actual_lot: Optional[Literal["Common", "IntradayOdd"]] = (
                    ("IntradayOdd" if int(req.quantity) < 1000 else "Common")
                    if self.market == "TW"
                    else None
                )
                est_fees = self._calc_fees(
                    "BUY",
                    int(req.quantity),
                    eff_price,
                    extra_monthly_vol_usd=other_open_buy_gross,
                    symbol=req.symbol,
                    order_type=req.order_type,
                    tif=req.tif,
                    actual_order_lot=tw_actual_lot,
                )
                buy_gate_est_gross = float(est_fees.gross_order_value_usd)
                buy_gate_est_net = float(est_fees.buy_cash_reserve_net)
                gate = self._evaluate_buy_cash_gate(
                    required_net_usd=est_fees.buy_cash_reserve_net,
                    candidate_gross_usd=est_fees.gross_order_value_usd,
                    exclude_order_id=order_id,
                    exclude_comp_id=exclude_comp_id,
                    exclude_comp_ids=exclude_comp_ids,
                    exclude_staged_bot_leg=exclude_staged_bot_leg,
                    symbol=req.symbol,
                    notify_on_block=True,
                    respect_fail_cache=True,
                )
                if not gate["allowed"]:
                    raise _InsufficientFundsBlockedOrder(
                        str(gate["reason"]),
                        block_code=str(gate.get("block_code") or "insufficient_cash"),
                    )
                buy_gate_est_net = float(gate.get("required_net_usd", buy_gate_est_net))
                if gate.get("broker_available_cash_usd") is not None:
                    buy_gate_snap_avail = float(gate["broker_available_cash_usd"])
                if gate.get("broker_earmark_usd") is not None:
                    buy_gate_snap_earmark = float(gate["broker_earmark_usd"])
                self._maybe_emit_buy_cash_recovered(gate, symbol=req.symbol)
            except (_KillSwitchBlockedOrder, _InsufficientFundsBlockedOrder, MutationCancelledError):
                raise
            except Exception as exc:
                logger.exception(
                    "Unexpected error in pre-submit anti-default BUY gate for %s (blocking before broker): %s",
                    req.symbol,
                    exc,
                )
                raise _InsufficientFundsBlockedOrder(
                    f"防違約安全閘門檢查異常（未送單，將自動重試）：{exc}",
                    block_code="balance_unavailable",
                ) from exc

        if self.db.active_mode in LIVE_ACCOUNT_IDS or (order_id and isinstance(self.broker, (ShioajiTWBroker, ShioajiUSBroker))):
            identity = self._session_order_identity()
            draft = self.db.get_order_by_id(order_id) if order_id else None
            cid = (draft and draft.comp_id) or exclude_comp_id
            if (not identity or (cid and not self._comp_account_matches(self.db.get_compensation_order(cid)))
                    or (order_id and not evidence.account_matches(self.db, order_id, identity, bind=True))
                    or (not order_id and not self.db.verify_live_account(
                        self.db.active_mode, evidence.account_digest(identity), allow_pin=False))):
                return BrokerOrderResult("", "rejected", None, 0, 0, message="下單帳戶與原委託不符，已停止送單。")

        if exclude_comp_id:
            with self.db.atomic():
                comp = self.db.get_compensation_order(exclude_comp_id)
                if comp and (comp.status == "cancelled_user" or self.db.cancel_comp_if_marked(comp)):
                    raise _KillSwitchBlockedOrder("使用者已取消補償單，未送出委託")

        # Final non-blocking re-check AFTER DB & live balance checks (closes any wait window!):
        check_mutation_cancelled("pre-broker-submit-final")
        with self._kill_state_lock:
            if self._emergency_kill_latch:
                raise _KillSwitchBlockedOrder("緊急急停已啟動（等待資料庫期間觸發），送單前最終閘門已攔截委託")
        # P0-7: TW 13:25-13:30 closing call auction accepts only LMT/ROD (definitely-unsent clean rejection)
        final_session = self.get_market_session() if split_day else None
        auction_block = self._closing_auction_block(
            req.order_type, req.tif, final_session, orig_order_type=orig_order_type)
        if split_day:
            spot_receipt.require_split_session(
                final_session, split_day, req.order_type, req.tif, orig_order_type=orig_order_type)
        if auction_block is not None:
            return auction_block
        mark_broker_entered()
        res = self.broker.place_order(req)
        if req.action == "BUY" and res.status != "rejected":
            if res.status == "filled":
                self._invalidate_live_balance_cache()
            elif order_id:
                with self._bal_cache_lock:
                    self._bal_cache_gen += 1
                    # R2 P2-A: Advance observed baseline to the gate's own snapshot so a stale pre-preview
                    # baseline can NEVER fabricate an artificial drop on the next refresh!
                    if buy_gate_snap_avail is not None:
                        self._last_observed_broker_avail = buy_gate_snap_avail
                        self._last_observed_broker_earmark = buy_gate_snap_earmark
                    self._post_bal_snap_buy_orders[order_id] = {
                        "est_gross": buy_gate_est_gross,
                        "est_net": buy_gate_est_net,
                        "remaining_qty": int(req.quantity),
                        "submit_mono": time.monotonic(),
                        "recorded_at_avail": buy_gate_snap_avail,
                        "closed_pending_drop": False,
                    }
        return res

    def _rollback_unsent_order(
        self,
        order_id: str,
        bot_id: Optional[str] = None,
        leg_type: Optional[str] = None,
        leg_index: Optional[int] = None,
    ) -> bool:
        """P2-2 (Round 8): Roll back a definitely-unsent `pending_submit` order (blocked BEFORE `place_order`).
        Records `order_id` in `_unsent_rollback_queue` FIRST so if SQLite is still locked, subsequent ticks
        automatically retry the rollback until it succeeds (never leaving a trailing stop blocked!).
        """
        self._unsent_rollback_queue[order_id] = {
            "order_id": order_id,
            "bot_id": bot_id,
            "leg_type": leg_type,
            "leg_index": leg_index,
        }
        try:
            with self.db.atomic():
                ord_row = self.db.get_order_by_id(order_id)
                if ord_row is not None and ord_row.status == "pending_submit":
                    self.db.delete_order(order_id)
                    self.db.delete_kv("deferred_t1_plan:" + order_id)
                    self.db.delete_kv("order_acct:" + order_id)
                if bot_id and leg_type in ("tranche", "tp_tier") and leg_index is not None:
                    bot = self.db.get_bot(bot_id)
                    if bot is not None:
                        if leg_type == "tranche":
                            tr = next((t for t in bot.tranches if t.index == leg_index), None)
                            if (
                                tr is not None
                                and tr.staged_order_id in (order_id, None)
                                and tr.status in ("submitted", "staged")
                            ):
                                # Round 2 P2-5: Keep tranche locked if any sibling BUY order for this tranche is still active/reserved!
                                sibs = self._open_buy_orders_for_tranche(
                                    bot.id, leg_index, bot.cycle_count, exclude_order_id=order_id
                                )
                                if sibs:
                                    any_u_sib = any(
                                        s.status in ("unknown", "needs_review", "pending_submit") for s in sibs
                                    )
                                    tr.status = "unknown" if any_u_sib else "submitted"
                                    tr.staged_order_id = sibs[0].broker_order_id or sibs[0].id
                                else:
                                    tr.status = "waiting"
                                    tr.staged_order_id = None
                                    tr.staged_at = None
                                self.db.save_bot(bot)
                        elif leg_type == "tp_tier":
                            tp = next((t for t in bot.tp_tiers if t.tier == leg_index), None)
                            if (
                                tp is not None
                                and tp.staged_order_id in (order_id, None)
                                and tp.status in ("submitted", "staged", "exiting")
                            ):
                                tp.status = self._idle_tier_status(bot, tp)
                                tp.staged_order_id = None
                                tp.staged_at = None
                                self.db.save_bot(bot)
            self._unsent_rollback_queue.pop(order_id, None)
            return True
        except Exception:
            logger.exception(
                "Deferred rollback of unsent pending_submit order %s (bot=%s %s#%s) due to DB error; will retry next tick",
                order_id,
                bot_id,
                leg_type,
                leg_index,
            )
            return False

    def _flush_unsent_rollbacks(self) -> int:
        """P2-2 (Round 8): Retry any pending rollbacks of definitely-unsent orders (must hold `_engine_lock`)."""
        if not self._unsent_rollback_queue:
            return 0
        repaired = 0
        for spec in list(self._unsent_rollback_queue.values()):
            if self._rollback_unsent_order(
                order_id=spec["order_id"],
                bot_id=spec.get("bot_id"),
                leg_type=spec.get("leg_type"),
                leg_index=spec.get("leg_index"),
            ):
                repaired += 1
        return repaired

    def _report_corrupt_bots(self, corrupt_rows: list[dict[str, str]]) -> list[dict[str, Any]]:
        """P2-4: Emit & notify once per corrupt bot row WITHOUT overwriting or deleting it."""
        events: list[dict[str, Any]] = []
        for row in corrupt_rows:
            bid = row.get("bot_id") or ""
            if bid in self._alerted_corrupt_bot_ids:
                continue
            self._alerted_corrupt_bot_ids.add(bid)
            ev = {
                "event": "corrupt_bot_row_detected",
                "bot_id": bid,
                "symbol": row.get("symbol") or "",
                "status": row.get("status") or "",
                "error": row.get("error") or "",
            }
            events.append(ev)
            self._push_notifications([ev])
        return events

    def _report_corrupt_custom_etfs(self, corrupt_rows: list[dict[str, str]]) -> list[dict[str, Any]]:
        """P2-7: Emit & notify once per corrupt custom_etf row WITHOUT overwriting or deleting it."""
        events: list[dict[str, Any]] = []
        for row in corrupt_rows:
            eid = row.get("etf_id") or ""
            if eid in self._alerted_corrupt_etf_ids:
                continue
            self._alerted_corrupt_etf_ids.add(eid)
            ev = {
                "event": "corrupt_custom_etf_row_detected",
                "etf_id": eid,
                "ticker": row.get("ticker") or "",
                "error": row.get("error") or "",
            }
            events.append(ev)
            self._push_notifications([ev])
        return events

    def _report_corrupt_manual_positions(
        self, corrupt_rows: list[dict[str, str]]
    ) -> list[dict[str, Any]]:
        """R2 P3-11: Emit & notify once per corrupt manual_position row WITHOUT overwriting or deleting it."""
        events: list[dict[str, Any]] = []
        for row in corrupt_rows:
            sym = row.get("symbol") or ""
            if sym in self._alerted_corrupt_manual_symbols:
                continue
            self._alerted_corrupt_manual_symbols.add(sym)
            ev = {
                "event": "corrupt_manual_position_row_detected",
                "symbol": sym,
                "error": row.get("error") or "",
            }
            events.append(ev)
            self._push_notifications([ev])
        return events

    def get_account_display_label(self, settings: Optional[AppSettings] = None) -> str:
        s = settings if settings is not None else self.db.get_settings()
        custom = (s.account_label or "").strip()
        if custom:
            return custom
        return DEFAULT_ACCOUNT_LABELS.get(self.db.active_mode, self.db.active_mode)

    def _tag_events(
        self, events: list[dict[str, Any]], settings: Optional[AppSettings] = None
    ) -> list[dict[str, Any]]:
        if not events:
            return events
        lbl: Optional[str] = None
        for ev in events:
            if isinstance(ev, dict):
                ev.setdefault("account_id", self.db.active_mode)
                if "account_label" not in ev:
                    if lbl is None:
                        try:
                            lbl = self.get_account_display_label(settings)
                        except Exception:
                            lbl = DEFAULT_ACCOUNT_LABELS.get(self.db.active_mode, self.db.active_mode)
                    ev["account_label"] = lbl
        return events

    def _default_reconciliation(self) -> dict[str, Any]:
        # Runs before `self.broker` exists: the account id decides. Only paper ledgers are local-only by design;
        # broker accounts (simulation / live / IBKR) simply have not reconciled yet.
        mode = self.db.active_mode
        is_paper = mode in PAPER_ACCOUNT_IDS
        st = "paper_simulated" if is_paper else "unavailable"
        if is_paper:
            cash_msg, msg = "模擬盤本機帳本，免外部券商資金對帳", "模擬盤本機撮合，免外部券商對帳"
        elif mode in SIMULATION_ACCOUNT_IDS:
            cash_msg = "模擬帳號以本機模擬資金池為準，不與券商餘額對帳"
            msg = "尚未完成首次券商委託／庫存對帳（按「同步」或重新連線後自動更新）"
        else:
            cash_msg = f"尚未取得券商 {self.currency} 交割戶餘額（待首次對帳）"
            msg = "尚未完成首次券商委託／庫存對帳（按「同步」或重新連線後自動更新）"
        return {
            "status": st,
            "positions_verified": False,
            "last_sync_at": None,
            "open_orders_count": 0,
            "needs_review_count": 0,
            "mismatches": [],
            "cash": {
                "supported": False,
                "status": st,
                "currency": self.currency,
                "local_broker_cash_usd": 0.0,
                "local_skimmed_pool_usd": 0.0,
                "local_expected_broker_usd": 0.0,
                "local_reserved_buy_usd": 0.0,
                "broker_available_cash_usd": None,
                "broker_total_cash_usd": None,
                "pending_settlement_usd": 0.0,
                "diff_usd": 0.0,
                "tolerance_usd": 1.0,
                "auto_synced": False,
                "message": cash_msg,
            },
            "message": msg,
        }

    def _push_notifications(self, events: list[dict[str, Any]]) -> None:
        if events and self.on_notify_events:
            to_push = [e for e in events if isinstance(e, dict) and not e.get("_notified")]
            if not to_push:
                return
            self._tag_events(to_push)
            try:
                self.on_notify_events(to_push)
            except Exception:
                logger.exception("Error enqueueing Telegram notifications")
            else:
                for e in to_push:
                    e["_notified"] = True

    def _on_async_broker_sync(self) -> None:
        try:
            events = self.sync_broker_orders()
            if events:
                self._push_notifications(events)
                self._emit("refresh", {"events": events})
        except Exception:
            logger.exception("Async broker order sync failed")

    def _is_quote_tradable(self, quote: Quote, *, require_rth_ready: bool = False) -> bool:
        """Fail-closed quote guard:
        - Rejects halted/suspended stocks (`is_halted=True`, Shioaji `tradable_status` 2 or 3).
        - In live/sim broker modes ONLY allows fresh whitelisted live sources (NEVER overrides/snapshots!).
        - When `require_rth_ready=True` (RTH execution / open compensation), rejects pre-open snapshots
          where `open <= 0` or `snap.session != Regular` so yesterday's close is NEVER mistaken for today's open!
        """
        if quote.is_halted:
            logger.warning(
                "Skipping evaluation/execution for %s due to halted/suspended quote (source=%s, price=%s)",
                quote.symbol,
                quote.source,
                quote.price,
            )
            return False
        if self._is_paper_broker():
            return quote.price > 0
        allowed_sources = ("shioaji_us", "shioaji_tw", "yahoo")
        if (
            quote.price <= 0
            or quote.is_override
            or quote.is_stale
            or (quote.source == "shioaji_tw" and not fresh_tw_source(quote))
            or (isinstance(self.broker, ShioajiUSBroker) and quote.source == "shioaji_us"
                and not fresh_us_source(quote))
            or quote.source not in allowed_sources
            or (require_rth_ready and not quote.rth_session_ready)
        ):
            logger.warning(
                "Skipping live evaluation/execution for %s due to non-tradable quote (source=%s, override=%s, stale=%s, rth_ready=%s, req_rth=%s, price=%s)",
                quote.symbol,
                quote.source,
                quote.is_override,
                quote.is_stale,
                quote.rth_session_ready,
                require_rth_ready,
                quote.price,
            )
            return False
        # P2-4: Yahoo fallback quotes carry `regularMarketTime` as `quote.timestamp` (yesterday's close
        # before today's first RTH print). Require today's market date at >= open and <= 15m freshness!
        if require_rth_ready and quote.source == "yahoo":
            today_et = (self.get_market_session().et_date_str or "").strip()
            if not today_et or not self._is_fresh_rth_quote(quote, today_et, market=self.market):
                logger.warning(
                    "Skipping live RTH evaluation/execution for %s due to non-RTH/stale Yahoo fallback quote (ts=%s, today=%s, price=%s)",
                    quote.symbol,
                    quote.timestamp,
                    today_et,
                    quote.price,
                )
                return False
        return True

    def _is_quote_usable_for_valuation(self, quote: Optional[Quote]) -> bool:
        """R2-1/R2-2: Valuation-only quote check (distinct from trade execution!).
        In live/sim modes, accepts last real `shioaji_us`/`shioaji_tw`/`yahoo` quotes even when stale (nights/weekends),
        while strictly rejecting static placeholders (`snapshot`/`fallback`), overrides, and <= 0 prices.
        """
        if quote is None or quote.price <= 0:
            return False
        if self._is_paper_broker():
            return True
        # `twse_mis` = free TWSE real-time browse quote: display/valuation ONLY (never tradable, see `_is_quote_tradable`)
        return (not quote.is_override) and (
            quote.source in ("shioaji_us", "shioaji_tw", "yahoo", "twse_mis")
        )

    def _is_quote_usable_for_offhours_planning(self, quote: Optional[Quote]) -> bool:
        """Fail-closed quote check strictly for OFF-HOURS planning / next-open queuing
        (bot creation, immediate T1 queuing, manual spot & Custom ETF off-hours reservations — NEVER direct broker submission!).
        - Rejects `None`, `price <= 0`, and halted/suspended stocks (`is_halted=True`).
        - In non-paper modes rejects `is_override=True` and static placeholders (`snapshot`/`fallback`/`unavailable`).
        - Accepts genuine last exchange close / extended print from `("shioaji_us", "shioaji_tw", "yahoo")`
          even when `is_stale=True` (>15 min past market close).
        - Actual RTH open flush / live broker execution ALWAYS enforces full `_is_quote_tradable(require_rth_ready=True)`.
        """
        if quote is None or quote.price <= 0 or quote.is_halted:
            return False
        if self._is_paper_broker():
            return True
        return (not quote.is_override) and (quote.source in ("shioaji_us", "shioaji_tw", "yahoo"))

    def _emit(self, event_type: str, payload: dict[str, Any]) -> None:
        if self.on_event:
            try:
                self.on_event(
                    {
                        "type": event_type,
                        "account_id": self.db.active_mode,
                        "data": payload,
                        "ts": utc_now_iso(),
                    }
                )
            except Exception:
                pass

    def _build_broker(self, settings: AppSettings) -> BrokerAdapter:
        fee_rate = settings.fee_rate_pct / 100.0
        if settings.broker_type in ("shioaji_sim", "shioaji_live"):
            settings_copy = settings.model_copy(
                update={"shioaji_simulation": settings.broker_type == "shioaji_sim"}
            )
            return ShioajiUSBroker(settings=settings_copy, market_data=self.market_data, ledger=self.db)
        if settings.broker_type in ("shioaji_tw_sim", "shioaji_tw_live"):
            settings_copy = settings.model_copy(
                update={"shioaji_simulation": settings.broker_type == "shioaji_tw_sim"}
            )
            return ShioajiTWBroker(settings=settings_copy, market_data=self.market_data, ledger=self.db)
        if settings.broker_type == "ibkr":
            return IBKRStubBroker(market_data=self.market_data)
        if settings.broker_type == "paper_tw":
            return PaperBroker(
                market_data=self.market_data,
                market="TW",
                tw_fee_discount=settings.tw_fee_discount,
                tw_odd_lot_min_fee_twd=settings.tw_odd_lot_min_fee_twd,
                tw_common_lot_min_fee_twd=settings.tw_common_lot_min_fee_twd,
                tw_stock_tax_rate_pct=settings.tw_stock_tax_rate_pct,
                tw_etf_tax_rate_pct=settings.tw_etf_tax_rate_pct,
            )
        return PaperBroker(market_data=self.market_data, fee_rate=fee_rate, market="US")

    def validate_broker_mode_switch(
        self, target_mode: BrokerType, confirm_live_switch: bool = False
    ) -> None:
        """Multi-account switch guard:
        - Each account (`paper` / `paper_tw` / `shioaji_sim` / `shioaji_tw_sim` / `shioaji_live` / `shioaji_tw_live` / `ibkr`)
          has its own physically isolated DB & engine.
        - Entering ANY real-money live trading account (`shioaji_live` / `shioaji_tw_live`) mandates `confirm_live_switch=True`.
        """
        with self._engine_lock:
            cur_mode = self.broker.broker_type
            if target_mode == cur_mode:
                return
            if target_mode in LIVE_ACCOUNT_IDS and not confirm_live_switch:
                lbl = DEFAULT_ACCOUNT_LABELS.get(target_mode, target_mode)
                raise ValueError(
                    f"切換至「{lbl} ({target_mode})」需要明確二次確認（confirm_live_switch=true）"
                )

    @contextmanager
    def _mutation_lock(self, stage: str):
        """P1-2 (Round 5): Acquire `_engine_lock` AND verify the HTTP mutation has not timed out before proceeding."""
        with self._engine_lock:
            check_mutation_cancelled(stage)
            yield

    def reset_paper_sandbox(self) -> dict[str, Any]:
        """Paper-mode ONLY helper to wipe demo/test bots, positions, signals, orders & reset pools."""
        with self._mutation_lock("reset_paper_sandbox"):
            if not self._is_paper_broker() or not self._is_paper_mode():
                raise ValueError("僅限紙上模擬（Paper）帳號可重置測試帳本；永豐模擬／實盤與 IBKR 帳號不可重置")
            self.market_data.clear_all_overrides()
            self.db.reset_active_ledger()
            if isinstance(self.broker, PaperBroker):
                self.broker._resting_orders.clear()
                self.broker._cancelled_ids.clear()
            self._last_reconciliation = self._default_reconciliation()
            self._invalidate_live_balance_cache(clear_post_snap=True)
            with self._bal_cache_lock:
                self._cash_block_active = False
                self._cash_block_alert_notified = False
                self._last_cash_block_reason = ""
                self._blocked_buy_requirements.clear()
                self._insufficient_buy_requirements.clear()
                self._last_cash_block_alert_mono.clear()
                self._last_cash_recovery_alert_mono = 0.0
                self._pending_cash_recovery_event = None
            self._emit("refresh", {"reset": True})
            return {"ok": True, "message": "已清空模擬盤測試帳本與部位"}

    def _assert_broker_ledger_match(self) -> None:
        """P0-7: Hard invariant — NEVER send an order if broker adapter mode != active SQLite ledger mode!"""
        if self.broker.broker_type != self.db.active_mode:
            raise RuntimeError(
                f"券商模式 ({self.broker.broker_type}) 與作用中帳本 ({self.db.active_mode}) 不一致，已中止下單！"
            )

    def _effective_order_date_for_session(self, session: MarketSessionInfo) -> Optional[str]:
        """P2-3: Persist exact effective trading date when an off-hours order targets a FUTURE trading day."""
        if isinstance(self.broker, PaperBroker):
            eff = self.broker._effective_trading_date(session)
            return eff if (eff and eff != session.et_date_str) else None
        return None

    def _report_broker_health_transition(self) -> Optional[dict[str, Any]]:
        """P1-4 / P2-3: Unified disconnect/recovery state machine for non-paper brokers.
        - Notifies ONCE immediately on disconnect transition (even with zero pending signals/compensations!).
        - Throttles offline reminders to once every 10 minutes (600s), returning non-notifying
          `broker_unhealthy_suppressed` during cooldown to prevent 10s spam.
        - Notifies ONCE immediately on recovery (`broker_recovered_alert`).
        - All directly pushed alerts are marked `_notified=True` AFTER `on_notify_events` completes,
          preventing both dropped notifications AND >5s duplicate pushes!
        """
        if self._is_paper_broker():
            return None
        if self.broker.is_healthy():
            if not self._broker_was_unhealthy:
                return None
            self._broker_was_unhealthy = False
            st_ok = self.broker.get_status()
            rec_ev = {
                "event": "broker_recovered_alert",
                "broker_type": self.broker.broker_type,
                "message": f"券商連線已恢復正常（{st_ok.account_id or self.broker.broker_type}），自動交易與對帳恢復執行",
            }
            self._emit("broker_recovered_alert", rec_ev)
            self._push_notifications([rec_ev])
            rec_ev["_notified"] = True
            return rec_ev

        now_m = time.monotonic()
        st = self.broker.get_status()
        msg = f"券商連線異常或降級（{st.message}），暫停自動送單與同步且不累進機器人拒單次數"
        if self.broker.broker_type in SHIOAJI_ACCOUNT_IDS and self._in_broker_maintenance_window():
            # P0-4: 06:00-08:00 TW SinoPac daily maintenance -> silent backoff reconnect, no emergency alerts
            # (SinoPac accounts only: an IBKR / paper outage in that window is a real outage, not 永豐 maintenance)
            return {
                "event": "broker_unhealthy_suppressed",
                "broker_type": self.broker.broker_type,
                "message": f"永豐每日系統維護時段（06:00–08:00），靜默退避重連中：{st.message}",
                "_notified": True,
            }
        should_notify = (not self._broker_was_unhealthy) or (
            now_m - self._last_broker_unhealthy_alert_mono >= 600.0
        )
        self._broker_was_unhealthy = True
        if should_notify:
            self._last_broker_unhealthy_alert_mono = now_m
            ev = {
                "event": "broker_unhealthy_alert",
                "broker_type": self.broker.broker_type,
                "message": msg,
            }
            self._emit("broker_unhealthy_alert", ev)
            self._push_notifications([ev])
            ev["_notified"] = True
            return ev
        return {
            "event": "broker_unhealthy_suppressed",
            "broker_type": self.broker.broker_type,
            "message": msg,
            "_notified": True,
        }

    def _check_broker_healthy_for_order(self) -> Optional[dict[str, Any]]:
        """P1-5 / P1-4 / P2-3: Block order placement when non-paper broker is disconnected/degraded WITHOUT penalizing bot rejects."""
        self._assert_broker_ledger_match()
        if self._is_paper_broker():
            return None
        if self.broker.is_healthy():
            self._report_broker_health_transition()
            return None
        return self._report_broker_health_transition()

    def apply_settings_atomic(
        self,
        patch: dict[str, Any],
        confirm_live_switch: bool = False,
        pin_hash_override: Optional[str] = None,
        clear_pin: bool = False,
    ) -> dict[str, Any]:
        """P0-6 & P0-7: Validate, merge, save settings AND reload broker + DB mode inside ONE `_engine_lock`!
        Never touches `kill_switch` (kill_switch is exclusively controlled by `/api/kill-switch`).
        """
        with self._mutation_lock("apply_settings_atomic"):
            cur = self.db.get_settings()
            data = cur.model_dump()
            safe_patch = {k: v for k, v in patch.items() if k != "kill_switch"}

            target_broker = safe_patch.get("broker_type", cur.broker_type)
            if target_broker != cur.broker_type:
                if self.db.fixed_mode is not None:
                    raise ValueError(
                        "多帳號模式請使用頂部帳號切換器（/api/accounts/switch），不可直接覆寫已綁定帳號的券商類型"
                    )
                self.validate_broker_mode_switch(target_broker, confirm_live_switch=confirm_live_switch)

            if clear_pin:
                safe_patch["access_pin_hash"] = ""
                safe_patch["access_pin"] = ""
            elif pin_hash_override is not None:
                safe_patch["access_pin_hash"] = pin_hash_override
                safe_patch["access_pin"] = ""

            broker_changed = (
                target_broker != cur.broker_type
            ) or any(
                k.startswith("shioaji_") and safe_patch[k] != getattr(cur, k, None)
                for k in safe_patch
            )

            data.update(safe_patch)
            if float(data.get("proximity_withdraw_pct", 3.5)) <= float(data.get("proximity_stage_pct", 1.8)):
                raise ValueError(
                    "拉遠自動撤單門檻 (proximity_withdraw_pct) 必須大於逼近預掛門檻 (proximity_stage_pct)"
                )

            updated = AppSettings.model_validate(data)
            # P1-3: Persist ONLY changed fields via atomic read-merge-write so concurrent PIN/Telegram updates on another account are NEVER clobbered!
            self.db.save_settings(
                updated,
                sync_active_mode=False,
                fields_to_update=set(safe_patch.keys()),
            )

            broker_status = self.reload_broker(_check_cancel=False) if broker_changed else self.get_broker_status()
            return {"ok": True, "broker": broker_status, "broker_changed": broker_changed}

    def reload_broker(self, _check_cancel: bool = True, *, auto_connect: bool = True) -> dict[str, Any]:
        with self._engine_lock:
            if _check_cancel:
                check_mutation_cancelled("reload_broker")
            self._broker_generation += 1
            try:
                self.broker.disconnect()
            except Exception:
                logger.exception("Error disconnecting previous broker")
            target_mode = self.db.fixed_mode or self.db.get_settings().broker_type
            # P0-8: Switch to the physically isolated SQLite ledger BEFORE loading target account's settings & secrets!
            if self.db.fixed_mode is None:
                self.db.set_active_mode(target_mode)
            settings = self.db.get_settings()
            # P0-7: Always purge simulated price overrides when entering any non-paper broker mode!
            if settings.broker_type not in PAPER_ACCOUNT_IDS and self.market_data.allow_overrides:
                self.market_data.clear_all_overrides()
            self._last_reconciliation = self._default_reconciliation()
            self._invalidate_live_balance_cache(clear_post_snap=True)
            with self._bal_cache_lock:
                self._cash_block_active = False
                self._cash_block_alert_notified = False
                self._last_cash_block_reason = ""
                self._blocked_buy_requirements.clear()
                self._insufficient_buy_requirements.clear()
                self._last_cash_block_alert_mono.clear()
                self._last_cash_recovery_alert_mono = 0.0
                self._pending_cash_recovery_event = None
            self.broker = self._build_broker(settings)
            self._broker_was_unhealthy = False
            self.broker.set_order_callback(self._handle_broker_order_callback)
            self.broker.set_sync_trigger(self._on_async_broker_sync)
            status = self.broker.connect() if auto_connect else self.broker.get_status()
            self._emit("broker_status", status.__dict__)
            return status.__dict__

    def ensure_broker_connected_safe(self) -> bool:
        """P2-6: Generation-guarded reconnect so a concurrent mode switch NEVER leaves an orphaned logged-in broker."""
        with self._engine_lock:
            broker = self.broker
            gen = self._broker_generation
        reconnected = False
        try:
            reconnected = bool(broker.ensure_connected())
        except Exception:
            logger.exception("ensure_broker_connected_safe failed")
            return False
        with self._engine_lock:
            if self._broker_generation != gen:
                # Broker was swapped while this reconnect was in flight -> immediately log out the stale broker!
                try:
                    broker.disconnect()
                except Exception:
                    logger.exception("Error disconnecting superseded broker after concurrent mode switch")
                return False
            # P2-3: Always run unified disconnect/recovery health transition even if reconnect failed
            # so operator is notified ONCE on broker outage even with zero new signals!
            self._report_broker_health_transition()
        return reconnected

    def recover_on_startup(self) -> list[dict[str, Any]]:
        """P1-5 / P2-1 / P2-5: Quarantine corrupt compensation rows FIRST, reconcile broker orders,
        then recover any stuck 'processing' compensations without letting one bad row stall Live!
        """
        with self._engine_lock:
            events: list[dict[str, Any]] = []
            # P2-5: Quarantine corrupt compensation rows FIRST so recovery & bot evaluation NEVER stall!
            try:
                quarantined = self.db.quarantine_corrupt_compensation_rows()
                for q in quarantined:
                    q_ev = {
                        "event": "corrupt_row_quarantined",
                        "row_id": q["id"],
                        "symbol": q["symbol"],
                        "old_status": q["old_status"],
                        "error": q["error"],
                    }
                    events.append(q_ev)
                    self._push_notifications([q_ev])
            except Exception:
                logger.exception("Failed quarantining corrupt compensation rows during startup recovery")

            try:
                events.extend(self.sync_broker_orders(run_background=False))
            except Exception:
                logger.exception("Startup sync_broker_orders failed")

            self._recover_deferred_sales()
            events.extend(self._resume_cycle_cancels())
            events.extend(self._recover_stuck_processing_compensations())
            try:
                self._cleanup_legacy_semi_auto_state()
            except Exception:
                logger.exception("Startup cleanup of legacy semi-auto state failed")
            return events

    def _cleanup_legacy_semi_auto_state(self) -> None:
        """Expire pre-Phase-13 pending signals and persist healed bots (`BotConfig` itself unlocks
        `pending_approval` legs and upgrades `semi_auto` on load)."""
        expired = self.db.expire_legacy_pending_signals()
        if not expired:
            return
        logger.info("Expired %d legacy semi-auto signals", expired)
        for b in self.db.list_bots_safe()[0]:
            self.db.save_bot(b)

    def get_broker_status(self) -> dict[str, Any]:
        return self.broker.get_status().__dict__

    def seed_initial_demo_data_if_empty(self) -> None:
        """Seed realistic initial Paper bots matching the handover doc blueprint (ONLY in Paper mode, ONCE)."""
        settings = self.db.get_settings()
        if settings.broker_type != "paper" or self.db.active_mode != "paper":
            return
        # P2-1: Never re-seed after initial seed or after user explicitly reset Paper sandbox!
        if self.db.get_kv("demo_seeded_once") == "1":
            return
        if self.db.list_bots() or self.db.list_orders():
            self.db.set_kv("demo_seeded_once", "1")
            return

        settings = self.db.get_settings()
        fee_rate = settings.fee_rate_pct / 100.0

        # 1) SMH Wide-Grid #1: pre-filled Tranche 1 in Paper mode so chart, PnL, and TP ladder are immediately visible
        smh_q = self.broker.get_quote("SMH")
        smh_tranches = compute_tranche_plan(
            budget_usd=19272.0,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            anchor_mode="deep_dip",
            reference_high=smh_q.high_52w,
            current_price=smh_q.price,
            t1_anchor_price=smh_q.price,
            fee_rate=fee_rate,
        )
        t1_shares = max(smh_tranches[0].planned_shares, 1)
        t1_notional = round(t1_shares * smh_q.price, 2)
        t1_fee = round(t1_notional * fee_rate, 2)
        smh_tranches[0].filled_shares = t1_shares
        smh_tranches[0].fill_price = smh_q.price
        smh_tranches[0].filled_at = utc_now_iso()
        smh_tranches[0].status = "filled"

        smh_bot = BotConfig(
            id="bot-smh-01",
            name="SMH 半導體寬網格 #1",
            symbol="SMH",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            status="holding",
            budget_usd=19272.0,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            tp1_pct=18.0,
            tp2_pct=30.0,
            trailing_stop_pct=9.0,
            skim_ratio_pct=70.0,
            reference_high=smh_q.high_52w,
            t1_anchor_price=smh_q.price,
            total_shares=t1_shares,
            avg_cost=smh_q.price,
            total_cost_basis=round(t1_notional + t1_fee, 2),
            trailing_high_price=smh_q.price,
            fees_paid_usd=t1_fee,
            tranches=smh_tranches,
            tp_tiers=compute_tp_tiers(
                total_shares=t1_shares,
                avg_cost=smh_q.price,
                tp1_pct=18.0,
                tp2_pct=30.0,
                trailing_stop_pct=9.0,
                trailing_high_price=smh_q.price,
            ),
        )
        self.db.save_bot(smh_bot)

        # Record matching paper order & adjust broker cash cleanly
        seed_now = utc_now_iso()
        self.db.save_order(
            OrderRecord(
                id="ord-seed-smh-1",
                broker_order_id="PPR-SEED0001",
                broker_type="paper",
                bot_id=smh_bot.id,
                bot_name=smh_bot.name,
                leg_type="tranche",
                leg_index=1,
                symbol="SMH",
                action="BUY",
                order_type="LMT",
                tif="DAY",
                quantity=t1_shares,
                filled_quantity=t1_shares,
                cum_filled_value_usd=t1_notional,
                booked_fee_usd=t1_fee,
                limit_price=smh_q.price,
                fill_price=smh_q.price,
                notional_usd=t1_notional,
                fee_usd=t1_fee,
                status="filled",
                note="模擬盤示範建倉：第 1 批（25%）",
                created_at=seed_now,
                updated_at=seed_now,
            )
        )
        self.db.require_new_order_fill(
            order_id="ord-seed-smh-1",
            broker_order_id="PPR-SEED0001",
            symbol="SMH",
            action="BUY",
            delta_qty=t1_shares,
            cum_filled_qty=t1_shares,
            fill_price=smh_q.price,
            notional_usd=t1_notional,
            fee_usd=t1_fee,
            created_at=seed_now,
            time_verified=False,
        )
        pools = self.db.get_pools()
        pools.broker_cash_usd = round(pools.broker_cash_usd - t1_notional - t1_fee, 2)
        self.db.save_pools(pools)

        # 2) GRID Wide-Grid #2: monitoring in direct auto-execution mode (waiting for T1 trigger)
        grid_q = self.broker.get_quote("GRID")
        grid_tranches = compute_tranche_plan(
            budget_usd=19272.0,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            anchor_mode="deep_dip",
            reference_high=grid_q.high_52w,
            current_price=grid_q.price,
            fee_rate=fee_rate,
        )
        grid_bot = BotConfig(
            id="bot-grid-02",
            name="GRID 智慧電網寬網格 #2",
            symbol="GRID",
            strategy_type="wide_grid",
            execution_mode="full_auto",
            anchor_mode="deep_dip",
            status="monitoring",
            budget_usd=19272.0,
            tranche_weights=[25.0, 31.0, 44.0],
            buy_drops_pct=[0.0, 10.0, 20.0],
            tp1_pct=18.0,
            tp2_pct=30.0,
            trailing_stop_pct=9.0,
            skim_ratio_pct=70.0,
            reference_high=grid_q.high_52w,
            tranches=grid_tranches,
            tp_tiers=compute_tp_tiers(0, 0.0, 18.0, 30.0, 9.0),
        )
        self.db.save_bot(grid_bot)
        self.db.set_kv("demo_seeded_once", "1")

    # ---------- Watchlist & Preview ----------

    def _get_browse_quote(self, symbol: str) -> Quote:
        """Read-only browsing quote: live brokers serve streaming cache / free sources with ZERO `snapshots()`."""
        fn = getattr(self.broker, "get_browse_quote", None)
        return fn(symbol) if callable(fn) else self.broker.get_quote(symbol)

    def _prefetch_browse_quotes(self, symbols: list[str]) -> None:
        fn = getattr(self.broker, "prefetch_browse_quotes", None)
        if callable(fn):
            fn(symbols)
        else:
            self.broker.prefetch_quotes(symbols)

    def get_watchlist(self) -> list[WatchlistItem]:
        catalog = TW_WATCHLIST_CATALOG if self.market == "TW" else WATCHLIST_CATALOG
        custom_etfs, _corrupt_etfs = self.db.list_custom_etfs_safe()
        etf_const_syms = sorted(
            {c.symbol for e in custom_etfs for c in e.constituents if c.symbol not in catalog}
        )
        # P2-12 & Phase 11 P3-6: Single batch prefetch for catalog + bounded zero-stall fetch for Custom ETF constituents!
        # Push-first quota saver: browsing the watchlist NEVER calls broker `snapshots()` — subscribed symbols read
        # the streaming cache, everything else uses free sources (TWSE MIS real-time / Yahoo).
        try:
            self._prefetch_browse_quotes(list(catalog.keys()))
        except Exception:
            logger.debug("Watchlist catalog browse prefetch failed; falling back to per-symbol cache")
        items: list[WatchlistItem] = []
        quote_cache: dict[str, Quote] = {}
        for sym, meta in catalog.items():
            q = self._get_browse_quote(sym)
            quote_cache[sym] = q
            val_q, val_is_stale = self._resolve_valuation_quote(sym, q)
            if q.source == "twse_mis" and not q.is_stale and (val_q is None or val_is_stale):
                val_q, val_is_stale = q, False
            no_live_quote = (not self._is_paper_broker()) and val_q is None
            disp_q = val_q if val_q is not None else q
            bars = self.broker.get_kbars(sym, days=30)
            spark = [b.close for b in bars[-24:]] if bars else ([] if no_live_quote else [disp_q.price])
            items.append(
                WatchlistItem(
                    symbol=sym,
                    name_zh=meta["name_zh"],
                    theme=meta["theme"],
                    category=meta["category"],
                    price=disp_q.price,
                    change_pct=disp_q.change_pct,
                    high_52w=disp_q.high_52w,
                    low_52w=disp_q.low_52w,
                    drawdown_pct=disp_q.drawdown_pct,
                    tag=meta["tag"],
                    is_simulated_override=False if no_live_quote else disp_q.is_override,
                    source=q.source if no_live_quote else disp_q.source,
                    is_stale=True if no_live_quote else val_is_stale,
                    quote_unavailable=no_live_quote,
                    sparkline=spark,
                )
            )
        # Phase 11: Append user-created Custom ETFs as first-class watchlist entries (bounded prefetch, ZERO blocking per-symbol fallback!)
        is_paper = self._is_paper_broker()
        if etf_const_syms:
            try:
                bounded_etf_q = self._prefetch_and_read_etf_quotes_bounded(
                    etf_const_syms, paper_budget_sec=2.0
                )
                quote_cache.update(bounded_etf_q)
            except Exception:
                logger.warning("Watchlist bounded Custom ETF quote prefetch failed; using cached quotes")
        req_d = self._effective_base_price_et_date()
        for etf in custom_etfs:
            try:
                etf_syms = [c.symbol for c in etf.constituents]
                etf_quotes: dict[str, Quote] = {}
                for sym in etf_syms:
                    q_c = quote_cache.get(sym)
                    if q_c is None:
                        q_c = self.market_data.get_cached_or_fallback_quote(sym)
                        quote_cache[sym] = q_c
                    etf_quotes[sym] = q_c
                enriched = self._enrich_custom_etf(etf, quotes_map=etf_quotes)
                live_nav = round(float(enriched.get("virtual_nav") or etf.base_nav or 100.0), 2)
                nav_verified = bool(enriched.get("nav_verified", True))
                no_live_etf = not nav_verified
                day_chg = round(float(enriched.get("day_change_pct") or 0.0), 2)
                any_stale = any(bool(c.get("is_stale")) for c in enriched.get("constituents", []))

                spark: list[float] = []
                high_52w = 0.0
                low_52w = 0.0
                dd = 0.0
                if not no_live_etf:
                    # Zero-network read of cached constituent bars for sparkline & 52W range
                    bars_by_sym: dict[str, list[KBar]] = {}
                    has_real_bars = False
                    for sym in etf_syms:
                        b_cached, src_c = self.market_data.get_cached_kbars_no_network(
                            sym, 260, apply_override=False
                        )
                        if b_cached and src_c not in ("unavailable", "simulated"):
                            bars_by_sym[sym] = b_cached
                            has_real_bars = True
                        else:
                            bars_by_sym[sym] = []
                    data_src = "yahoo" if has_real_bars else "unavailable"
                    if (not has_real_bars) and is_paper:
                        for sym in etf_syms:
                            bars_by_sym[sym] = self.market_data.get_simulated_kbars_direct(
                                sym, 260, apply_override=False
                            )
                        if any(bars_by_sym.values()):
                            data_src = "simulated"

                    syn: dict[str, Any] = {}
                    comp_bars: list[dict[str, Any]] = []
                    if data_src != "unavailable":
                        adj_bp: Optional[dict[str, float]] = None
                        if etf.base_prices:
                            adj_bp = {}
                            for sym in etf_syms:
                                adj_p, _fac, _ok = self._get_split_adjusted_base_price_checked(
                                    etf, sym, required_et_date=req_d, until_et_date=""
                                )
                                if adj_p > 0:
                                    adj_bp[sym] = adj_p
                        syn = self._build_synthetic_etf_kbars(
                            constituent_specs=[(c.symbol, float(c.target_weight_pct)) for c in etf.constituents],
                            bars_by_sym=bars_by_sym,
                            live_quotes_by_sym=etf_quotes,
                            days=252,
                            base_prices=adj_bp,
                            base_nav=float(etf.base_nav or 100.0),
                            cost_basis_nav=None,
                            data_source=data_src,
                            nav_held=not nav_verified,
                            base_prices_date=(etf.base_prices_date or "").strip(),
                            base_prices_dates=dict(etf.base_prices_dates or {}),
                            base_prices_sources=dict(etf.base_prices_sources or {}),
                            base_prices_date_inferred=bool(etf.base_prices_date_inferred),
                        )
                        comp_bars = syn.get("bars") or []

                    # Phase 11 P2-3: Require BOTH `uses_base_prices` (same scale as `virtual_nav`)
                    # AND complete 100% constituent bar coverage (`missing_symbols == []`) before emitting
                    # sparkline / 52W high / drawdown! Never mix scales or partial weights!
                    complete_base_scale = (
                        bool(comp_bars)
                        and bool(syn.get("uses_base_prices"))
                        and not (syn.get("missing_symbols") or [])
                        and float(syn.get("coverage_weight_pct") or 0.0) >= 99.9
                    )
                    if complete_base_scale:
                        spark = [round(float(b["close"]), 2) for b in comp_bars[-24:]]
                        all_highs = [float(b["high"]) for b in comp_bars if float(b["high"]) > 0]
                        all_lows = [float(b["low"]) for b in comp_bars if float(b["low"]) > 0]
                        if live_nav > 0:
                            all_highs.append(live_nav)
                            all_lows.append(live_nav)
                        high_52w = round(max(all_highs), 2) if all_highs else 0.0
                        low_52w = round(min(all_lows), 2) if all_lows else 0.0
                        dd = round(((live_nav - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
                    else:
                        spark = []
                        high_52w = 0.0
                        low_52w = 0.0
                        dd = 0.0

                items.append(
                    WatchlistItem(
                        symbol=etf.ticker,
                        name_zh=etf.name,
                        theme=f"{etf.theme_label or '自訂主題'} · {len(etf.constituents)} 檔成分股",
                        category="custom_etf",
                        price=live_nav,
                        change_pct=day_chg,
                        high_52w=high_52w,
                        low_52w=low_52w,
                        drawdown_pct=dd,
                        tag=f"自組ETF · {len(etf.constituents)}檔",
                        is_simulated_override=False,
                        source="snapshot" if no_live_etf else "custom_etf_nav",
                        is_stale=True if no_live_etf else any_stale,
                        quote_unavailable=no_live_etf,
                        sparkline=spark,
                        is_custom_etf=True,
                        custom_etf_id=etf.id,
                        constituent_count=len(etf.constituents),
                    )
                )
            except Exception:
                logger.exception("Failed building watchlist item for custom ETF %s", etf.id)
        return items

    def _ensure_live_52w_reference(self, sym: str, q: Quote) -> Quote:
        """R2-P1-1: If a live Shioaji quote lacked cached 52W data (`high_52w_is_live=False`), fetch real Yahoo
        52W stats BEFORE acquiring `_engine_lock` so create_bot / preview_bot NEVER rely on static placeholders!
        """
        if self._is_paper_broker() or q.high_52w_is_live:
            return q
        try:
            base = self.market_data.get_raw_quote_no_override(sym)
        except Exception:
            return q
        if base.high_52w_is_live and base.source != "snapshot" and base.high_52w > 0:
            high_52w = round(max(base.high_52w, q.price), 2)
            low_52w = round(min(base.low_52w, q.price) if base.low_52w > 0 else q.price, 2)
            dd = round(((q.price - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
            return q.model_copy(
                update={
                    "high_52w": high_52w,
                    "low_52w": low_52w,
                    "drawdown_pct": dd,
                    "prev_close": base.prev_close,
                    "high_52w_is_live": True,
                }
            )
        return q

    def preview_bot(self, req: PreviewBotRequest) -> dict[str, Any]:
        if req.custom_etf_id:
            return self._preview_etf_bot(req)
        sym = self._validate_symbol_for_market(req.symbol)
        q = self.broker.get_quote(sym)
        if not self._is_paper_broker() and not (req.reference_high and req.reference_high > 0):
            q = self._ensure_live_52w_reference(sym, q)
            if not q.high_52w_is_live or q.high_52w <= 0:
                raise ValueError(
                    f"無法取得 {sym} 真實 52 週高點（source={q.source}, high_52w_is_live={q.high_52w_is_live}），{self._strict_acct_zh()}試算禁止使用靜態備援高點"
                )
        curr_p = req.current_price if (req.current_price and req.current_price > 0) else q.price
        ref_high = req.reference_high if (req.reference_high and req.reference_high > 0) else q.high_52w
        fee_rate = self._effective_buy_fee_rate(self.db.get_settings())
        return estimate_preview(
            budget_usd=req.budget_usd,
            tranche_weights=req.tranche_weights,
            buy_drops_pct=req.buy_drops_pct,
            anchor_mode=req.anchor_mode,
            reference_high=ref_high,
            current_price=curr_p,
            tp1_pct=req.tp1_pct,
            tp2_pct=req.tp2_pct,
            trailing_stop_pct=req.trailing_stop_pct,
            fee_rate=fee_rate,
            market=self.market,
            symbol=sym,
        )

    # ---------- Bot Lifecycle ----------

    def create_bot(
        self, req: CreateBotRequest, idempotency_key: Optional[str] = None
    ) -> BotConfig:
        check_mutation_cancelled("create_bot_pre")
        eff_idem = (idempotency_key or req.idempotency_key or "").strip() or None
        if req.custom_etf_id:
            return self._create_etf_bot(req, eff_idem)
        sym = self._validate_symbol_for_market(req.symbol)
        # Fetch quote & real 52W reference BEFORE acquiring _engine_lock so network latency never stalls fill settlement
        q = self.broker.get_quote(sym)
        if not self._is_paper_broker() and not (req.reference_high and req.reference_high > 0):
            q = self._ensure_live_52w_reference(sym, q)
        with self._mutation_lock("create_bot"):
            if eff_idem:
                cached = self.db.get_idempotency_result(eff_idem)
                if cached and cached.get("kind") == "bot" and cached.get("bot_id"):
                    existing = self.db.get_bot(str(cached["bot_id"]))
                    if existing is not None:
                        return existing
            settings = self.db.get_settings()
            create_session = self.get_market_session()
            if not self._is_paper_broker() and q.is_halted:
                raise ValueError(f"{sym} 目前暫停交易（halted），{self._strict_acct_zh()}禁止建立機器人")
            # P1-10 & R2-P1-1: In live/sim broker modes, refuse creating a bot with static/placeholder quotes or 52W high!
            # During RTH require full fresh `_is_quote_tradable(q)`; during off-hours (`not create_session.is_rth`),
            # accept genuine latest exchange closing quotes from Shioaji/Yahoo (`_is_quote_usable_for_offhours_planning(q)`),
            # because exchange closing snapshots naturally age >15 minutes after market close.
            if not self._is_paper_broker() and not (req.reference_high and req.reference_high > 0):
                create_quote_ok = (
                    self._is_quote_tradable(q)
                    if create_session.is_rth
                    else self._is_quote_usable_for_offhours_planning(q)
                )
                if not create_quote_ok or q.high_52w <= 0 or not q.high_52w_is_live:
                    raise ValueError(
                        f"無法取得 {sym} 有效行情與真實 52 週高點（source={q.source}, stale={q.is_stale}, halted={q.is_halted}, high_52w_is_live={q.high_52w_is_live}），{self._strict_acct_zh()}禁止以靜態備援價建立機器人"
                    )
            fee_rate = self._effective_buy_fee_rate(settings)
            ref_high = req.reference_high if (req.reference_high and req.reference_high > 0) else q.high_52w

            valid_bots, _ = self.db.list_bots_safe()
            existing_count = len(valid_bots) + 1
            default_label = "寬網格" if req.strategy_type == "wide_grid" else "核心分批"
            bot_name = (req.name or "").strip() or f"{sym} {default_label} #{existing_count}"

            tranches = compute_tranche_plan(
                budget_usd=req.budget_usd,
                tranche_weights=req.tranche_weights,
                buy_drops_pct=req.buy_drops_pct,
                anchor_mode=req.anchor_mode,
                reference_high=ref_high,
                current_price=q.price,
                fee_rate=fee_rate,
                market=self.market,
                symbol=sym,
            )
            untradable = tranche_plan_untradable_reason(tranches, req.anchor_mode)
            if untradable:
                raise ValueError(untradable)
            if req.immediate_first_tranche and tranches and tranches[0].planned_shares > 0:
                # Wave 2 (A1): 立即進場第 1 批 = buy at up to reference +cap% every trading day until filled
                tranches[0].immediate_cap_pct = float(settings.max_buy_gap_chase_pct)
                tranches[0].immediate_anchor_price = round(float(q.price), 4)
                tranches[0].immediate_anchor_date = (
                    target_trading_date_for_session(create_session, self.market) or create_session.et_date_str
                )
            tp_tiers = (
                compute_tp_tiers(
                    0,
                    0.0,
                    req.tp1_pct,
                    req.tp2_pct,
                    req.trailing_stop_pct,
                    market=self.market,
                    symbol=sym,
                )
                if req.strategy_type == "wide_grid"
                else []
            )

            bot = BotConfig(
                id=f"bot-{sym.lower()}-{uuid.uuid4().hex[:6]}",
                name=bot_name,
                symbol=sym,
                strategy_type=req.strategy_type,
                execution_mode=req.execution_mode,
                anchor_mode=req.anchor_mode,
                broker_mode=self.broker.broker_type,
                status="monitoring",
                is_paused=False,
                budget_usd=round(req.budget_usd, 2),
                tranche_weights=req.tranche_weights,
                buy_drops_pct=req.buy_drops_pct,
                tp1_pct=req.tp1_pct,
                tp2_pct=req.tp2_pct,
                trailing_stop_pct=req.trailing_stop_pct,
                skim_ratio_pct=req.skim_ratio_pct,
                slippage_limit_pct=req.slippage_limit_pct,
                reference_high=round(max(ref_high, q.price), 2),
                tranches=tranches,
                tp_tiers=tp_tiers,
                idempotency_key=eff_idem,
            )
            check_mutation_cancelled("create_bot_commit")
            with self.db.atomic():
                self.db.save_bot(bot)
                if eff_idem:
                    self.db.save_idempotency_result(
                        eff_idem, {"kind": "bot", "bot_id": bot.id}
                    )
            self._emit("bot_created", bot.model_dump())

            if req.immediate_first_tranche and tranches and tranches[0].planned_shares > 0:
                try:
                    t1_ev = self._handle_buy_trigger(
                        bot,
                        tranches[0],
                        q,
                        reason="開單立即觸發第 1 批建倉",
                        allow_offhours_queue=True,
                    )
                    # Rejected/unknown legs already push their own alert inside `_execute_buy`
                    t1_legs = (t1_ev.get("split_results") or [t1_ev]) if t1_ev else []
                    accepted = [
                        e for e in t1_legs
                        if e.get("event") in ("order_submitted", "order_filled", "compensation_queued")
                    ]
                    if accepted:
                        self._push_notifications(accepted)
                except MutationCancelledError:
                    # Bot itself was already persisted with idempotency key; leave T1 cleanly waiting!
                    logger.warning("create_bot immediate T1 aborted due to caller timeout; bot %s preserved", bot.id)
                bot = self.db.get_bot(bot.id) or bot

            return bot

    def update_bot(self, bot_id: str, req: UpdateBotRequest) -> Optional[BotConfig]:
        check_mutation_cancelled("update_bot_pre")
        # Pre-check symbol outside lock so quote HTTP I/O (only needed if grid params change) stays off lock!
        peek = self.db.get_bot(bot_id)
        if not peek:
            return None
        need_quote = any(
            v is not None
            for v in (req.anchor_mode, req.budget_usd, req.buy_drops_pct, req.reference_high)
        )
        etf_mkt = (
            self._snapshot_etf_market(self._load_bot_etf(peek.custom_etf_id), peek)
            if (need_quote and peek.custom_etf_id)
            else None
        )
        q = self.broker.get_quote(peek.symbol) if (need_quote and not peek.custom_etf_id) else None

        with self._mutation_lock("update_bot"):
            # P0-4: Always re-read fresh bot state INSIDE _engine_lock so concurrent fills are NEVER overwritten!
            bot = self.db.get_bot(bot_id)
            if not bot:
                return None

            settings = self.db.get_settings()
            fee_rate = self._effective_buy_fee_rate(settings)

            # P2-18: Validate merged TP1 < TP2 even when only one of them is patched!
            eff_tp1 = req.tp1_pct if req.tp1_pct is not None else bot.tp1_pct
            eff_tp2 = req.tp2_pct if req.tp2_pct is not None else bot.tp2_pct
            if bot.strategy_type == "wide_grid" and eff_tp2 <= eff_tp1:
                raise ValueError(
                    f"第 2 階停利 ({eff_tp2:g}%) 必須大於第 1 階停利 ({eff_tp1:g}%)"
                )

            # P2-4: Determine structural & TP changes and validate ALL guards BEFORE performing any pause side effects!
            grid_params_changed = (
                (req.anchor_mode is not None and req.anchor_mode != bot.anchor_mode)
                or (req.budget_usd is not None and req.budget_usd > 0 and round(req.budget_usd, 2) != bot.budget_usd)
                or (
                    req.buy_drops_pct is not None
                    and len(req.buy_drops_pct) == len(bot.tranche_weights)
                    and list(req.buy_drops_pct) != list(bot.buy_drops_pct)
                )
                or (req.reference_high is not None and req.reference_high > 0 and round(req.reference_high, 2) != bot.reference_high)
            )
            tp_params_changed = (
                (req.tp1_pct is not None and req.tp1_pct != bot.tp1_pct)
                or (req.tp2_pct is not None and req.tp2_pct != bot.tp2_pct)
                or (req.trailing_stop_pct is not None and req.trailing_stop_pct != bot.trailing_stop_pct)
            )

            reserved_for_bot = [o for o in self.db.list_reserved_orders() if o.bot_id == bot.id]

            # P0-4 / P1-16: Refuse mutating structural grid params while ANY open/in-flight orders exist!
            if grid_params_changed:
                has_active_orders = bool(reserved_for_bot) or (
                    bool(bot.custom_etf_id) and bool(self._etf_inflight(bot.id)[1])
                ) or any(
                    tr.status in ("staged", "submitted", "cancel_pending", "unknown")
                    for tr in bot.tranches
                )
                if has_active_orders:
                    raise ValueError(
                        "機器人尚有在途或待核對委託，禁止修改總預算／跌幅／基準高點等結構參數，請先撤單後再調整"
                    )

            etf_replan = (
                self._plan_etf_bot_update(bot, req, etf_mkt) if (grid_params_changed and etf_mkt is not None) else None
            )

            # P1-8 & P1-7: Refuse mutating TP1/TP2/trailing params while ANY TP SELL order
            # or active TP compensation order exists!
            if tp_params_changed and bot.strategy_type == "wide_grid":
                active_tp_comps = [
                    c
                    for c in (
                        self.db.list_compensation_orders(status="queued")
                        + self.db.list_compensation_orders(status="resting_limit")
                        + self.db.list_compensation_orders(status="processing")
                    )
                    if c.bot_id == bot.id and c.action == "SELL" and c.leg_type == "tp_tier"
                ]
                has_active_tp = (
                    any(o.action == "SELL" and o.leg_type == "tp_tier" for o in reserved_for_bot)
                    or any(
                        t.status in ("staged", "submitted", "cancel_pending", "unknown")
                        for t in bot.tp_tiers
                    )
                    or bool(active_tp_comps)
                )
                if has_active_tp:
                    raise ValueError(
                        "機器人尚有在途停利委託或鎖價補償單，請先取消或結案後再修改 TP1／TP2／移動停利參數"
                    )

            # Sell-only toggle persists immediately, so the pause branch's reload below keeps it
            if req.buy_paused is not None and req.buy_paused != bot.buy_paused:
                if req.buy_paused:
                    bot = self._halt_bot_buys(bot, "使用者停止加碼（只賣不買），自動撤銷在途買單與買進補償單")
                else:
                    bot.buy_paused = False
                    bot.buy_pause_reason = None  # user confirmed the corporate-action price basis (red-team P1-2)
                    if bot.pause_reason != "corporate_action":
                        bot.corporate_action_note = ""
                    for tr in bot.tranches:
                        tr.user_hold_date = None
                        for etf_leg in tr.etf_legs:
                            etf_leg.user_hold_date = None
                    self.db.save_bot(bot)

            # Apply pause/resume FIRST (so reload after _pause_bot_resources NEVER wipes patched fields! — P2-4)
            if req.status is not None:
                if req.status != "paused" and bot.custom_etf_id:
                    self._load_bot_etf(bot.custom_etf_id)
                if req.status == "paused":
                    self._pause_bot_resources(bot, "使用者設定機器人暫停，自動撤銷在途掛單與補償單")
                    bot = self.db.get_bot(bot_id) or bot
                    bot.is_paused = True
                    bot.status = "paused"
                    bot.pause_reason = "user"
                    bot.auto_resume_at = None
                    self._untradable_rth_since.pop(bot.id, None)
                else:
                    was_paused = bot.is_paused or bot.status == "paused"
                    if bot.pause_reason == "corporate_action" and bot.buy_pause_reason != "corporate_action":
                        bot.corporate_action_note = ""
                    bot.is_paused = False
                    bot.pause_reason = None
                    bot.auto_resume_at = None
                    bot.auto_recovery_attempts = 0
                    bot.consecutive_rejects = 0
                    bot.reject_backoff_until = None
                    bot.sell_consecutive_rejects = 0
                    bot.sell_reject_backoff_until = None
                    if was_paused:
                        self._reset_bot_tier3_reprice_state(bot)
                        self._reset_tier3_resting_order_reprice_cap(bot)
                        self._clear_user_holds(bot)
                        self._untradable_rth_since.pop(bot.id, None)
                    bot.status = self._derive_active_bot_status(bot)

            if req.name is not None:
                bot.name = req.name.strip() or bot.name
            if req.execution_mode is not None:
                bot.execution_mode = req.execution_mode
            if req.anchor_mode is not None and req.anchor_mode != bot.anchor_mode:
                bot.anchor_mode = req.anchor_mode
            if req.budget_usd is not None and req.budget_usd > 0 and round(req.budget_usd, 2) != bot.budget_usd:
                bot.budget_usd = round(req.budget_usd, 2)
            if (
                req.buy_drops_pct is not None
                and len(req.buy_drops_pct) == len(bot.tranche_weights)
                and list(req.buy_drops_pct) != list(bot.buy_drops_pct)
            ):
                bot.buy_drops_pct = list(req.buy_drops_pct)
            if req.tp1_pct is not None:
                bot.tp1_pct = req.tp1_pct
            if req.tp2_pct is not None:
                bot.tp2_pct = req.tp2_pct
            if req.trailing_stop_pct is not None:
                bot.trailing_stop_pct = req.trailing_stop_pct
            if req.skim_ratio_pct is not None:
                bot.skim_ratio_pct = req.skim_ratio_pct
            if req.slippage_limit_pct is not None:
                bot.slippage_limit_pct = req.slippage_limit_pct
            if req.reference_high is not None and req.reference_high > 0 and round(req.reference_high, 2) != bot.reference_high:
                bot.reference_high = round(req.reference_high, 2)

            if grid_params_changed and etf_replan is not None:
                self._apply_etf_replan(bot, etf_replan, allocations=True)
            elif grid_params_changed:
                cur_p = q.price if q is not None else (bot.t1_anchor_price or bot.reference_high or 100.0)
                recalc = compute_tranche_plan(
                    budget_usd=bot.budget_usd,
                    tranche_weights=bot.tranche_weights,
                    buy_drops_pct=bot.buy_drops_pct,
                    anchor_mode=bot.anchor_mode,
                    reference_high=bot.reference_high,
                    current_price=cur_p,
                    t1_anchor_price=bot.t1_anchor_price,
                    fee_rate=fee_rate,
                    market=self.market,
                    symbol=bot.symbol,
                )
                for i, new_t in enumerate(recalc):
                    if i < len(bot.tranches) and bot.tranches[i].status != "waiting":
                        continue
                    if i < len(bot.tranches):
                        bot.tranches[i].trigger_price = new_t.trigger_price
                        bot.tranches[i].allocated_usd = new_t.allocated_usd
                        bot.tranches[i].planned_shares = new_t.planned_shares
                        bot.tranches[i].drop_pct = new_t.drop_pct

            if bot.custom_etf_id:
                self._rebuild_etf_tiers(bot)
                self._refresh_etf_basket_status(bot)
            elif bot.strategy_type == "wide_grid":
                bot.tp_tiers = compute_tp_tiers(
                    total_shares=bot.total_shares,
                    avg_cost=bot.avg_cost,
                    tp1_pct=bot.tp1_pct,
                    tp2_pct=bot.tp2_pct,
                    trailing_stop_pct=bot.trailing_stop_pct,
                    trailing_high_price=bot.trailing_high_price,
                    trailing_armed=bot.trailing_armed,
                    existing_tiers=bot.tp_tiers,
                    market=self.market,
                    symbol=bot.symbol,
                )

            self.db.save_bot(bot)
            self._emit("bot_updated", bot.model_dump())
            return bot

    @staticmethod
    def _derive_active_bot_status(bot: BotConfig) -> str:
        if bot.trailing_armed and bot.total_shares > 0:
            return "trailing"
        if bot.total_shares > 0:
            return "holding"
        return "monitoring"

    def _idle_tier_status(self, bot: BotConfig, tier: Any, exclude_order_id: Optional[str] = None) -> str:
        """Status of a take-profit tier once one of its orders ended (cancelled / expired / rejected / unsent).
        Wave 2: whole + odd legs mean a tier can own SEVERAL working orders; Tier 3 stays `exiting` until it is
        explicitly reverted on a rebound or completely sold (the protective-exit intent never dies by itself)."""
        sibs = [o for o in self._open_tier_sell_orders(bot, tier.tier) if o.id != exclude_order_id]
        if sibs:
            if any(s.status in ("unknown", "needs_review") for s in sibs):
                return "unknown"
            return "exiting" if (tier.tier == 3 and tier.exit_active) else "submitted"
        if tier.tier == 3 and tier.exit_active and bot.total_shares > 0:
            return "exiting"
        if tier.tier != 3 and tier.planned_shares > 0 and tier.filled_shares >= tier.planned_shares:
            return "filled"
        return "armed" if (tier.tier == 3 and bot.trailing_armed) else "waiting"

    @staticmethod
    def _reset_bot_tier3_reprice_state(
        bot: BotConfig,
        clear_attempts: bool = True,
        preserve_anchor: bool = False,
    ) -> bool:
        """P0-1 / P0-2 / R1-P1-3: Reset Tier 3 trailing-stop repricing flags cleanly.
        Automated recovery MUST pass `preserve_anchor=True` so the 8% anti-crash floor NEVER compounds downward!
        """
        changed = False
        for t in bot.tp_tiers:
            if t.tier == 3:
                if t.pending_reprice:
                    t.pending_reprice = False
                    changed = True
                if clear_attempts:
                    if t.reprice_attempts != 0 or t.reprice_cooldown_until is not None:
                        t.reprice_attempts = 0
                        t.reprice_cooldown_until = None
                        changed = True
                    if not preserve_anchor and (
                        t.reprice_anchor_price is not None or t.reprice_et_date is not None
                    ):
                        t.reprice_anchor_price = None
                        t.reprice_et_date = None
                        changed = True
        return changed

    def _reset_tier3_resting_order_reprice_cap(self, bot: BotConfig) -> None:
        """P3-5: Also clear `reprice_attempts` on any open Tier 3 resting order when Tier 3 recovers/resumes."""
        for t in bot.tp_tiers:
            if t.tier == 3 and t.status in ("submitted", "exiting") and t.staged_order_id:
                ord_t3 = (
                    self.db.get_order_by_broker_id(t.staged_order_id)
                    or self.db.get_order_by_id(t.staged_order_id)
                )
                if (
                    ord_t3
                    and ord_t3.status in ("submitted", "partially_filled")
                    and ord_t3.reprice_attempts >= 3
                ):
                    ord_t3.reprice_attempts = 0
                    self.db.save_order(ord_t3)

    def _pause_bot_resources(self, bot: BotConfig, reason: str) -> None:
        """P1-2 / P0-2: Cancel staged/open orders, clear pending_reprice & cancel comps on pause."""
        self._withdraw_bot_staged_orders(bot, reason)
        for o in self.db.list_open_orders():
            if o.bot_id == bot.id and o.status in ("submitted", "partially_filled"):
                self._request_cancel_order(o, reason)
        self.db.cancel_compensation_orders_for_bot(bot.id, reason)
        self._halt_etf_baskets(bot.id, "機器人暫停")
        fresh_b = self.db.get_bot(bot.id)
        if fresh_b and self._reset_bot_tier3_reprice_state(fresh_b, clear_attempts=False):
            self.db.save_bot(fresh_b)

    def _halt_bot_buys(self, bot: BotConfig, reason: str) -> BotConfig:
        """Switch a bot to sell-only: persist the flag FIRST (so nothing re-buys while cancels are in flight),
        then pull staged / resting / queued BUYs. Take-profit and trailing-stop orders are untouched."""
        bot = self.db.get_bot(bot.id) or bot
        bot.buy_paused = True
        self.db.save_bot(bot)
        self._withdraw_bot_staged_orders(bot, reason, side="BUY")
        for o in self.db.list_open_orders():
            if o.bot_id == bot.id and o.action == "BUY" and o.status in ("submitted", "partially_filled"):
                self._request_cancel_order(o, reason)
        self.db.cancel_compensation_orders_for_bot(bot.id, reason, action="BUY")
        self._halt_etf_baskets(bot.id, "已停止加碼", "BUY")
        return self.db.get_bot(bot.id) or bot

    def _hold_bot_leg_after_user_cancel(
        self,
        bot_id: Optional[str],
        leg_type: Optional[str],
        leg_index: int,
        cycle_count: Optional[int],
        symbol: str = "",
    ) -> Optional[str]:
        """A user cancelling a bot order must stick. Without this the leg falls back to `waiting` and the next
        tick re-sends the identical order within seconds. Returns the held-through trading date, if any."""
        if not bot_id or leg_type not in ("tranche", "tp_tier"):
            return None
        bot = self.db.get_bot(bot_id)
        if not bot or (cycle_count is not None and cycle_count != bot.cycle_count):
            return None
        hold_date = target_trading_date_for_session(self.get_market_session(), self.market)
        if bot.custom_etf_id:
            return self._hold_etf_leg_after_user_cancel(bot, leg_type, leg_index, symbol, hold_date)
        if leg_type == "tranche":
            leg = next((t for t in bot.tranches if t.index == leg_index), None)
        else:
            leg = next((t for t in bot.tp_tiers if t.tier == leg_index), None)
        if leg is None or not hold_date:
            return None
        leg.user_hold_date = hold_date
        if leg_type == "tp_tier":
            leg.pending_reprice = False
        self.db.save_bot(bot)
        return hold_date

    @staticmethod
    def _is_leg_on_user_hold(leg: Any, session: MarketSessionInfo) -> bool:
        return bool(leg.user_hold_date and session.et_date_str and session.et_date_str <= leg.user_hold_date)

    @staticmethod
    def _clear_user_holds(bot: BotConfig) -> None:
        for leg in (*bot.tranches, *bot.tp_tiers):
            leg.user_hold_date = None
            for etf_leg in leg.etf_legs:
                etf_leg.user_hold_date = None

    def toggle_bot_pause(
        self, bot_id: str, paused: Optional[bool] = None
    ) -> Optional[BotConfig]:
        """P1-2 (Round 5) + R1-P1-1: Explicit `paused=True` on an `auto_reject_cooldown` bot ALWAYS upgrades it
        to a permanent user pause (`pause_reason='user'`, clears `auto_resume_at`, cancels deferred compensations)!
        """
        with self._mutation_lock("toggle_bot_pause"):
            bot = self.db.get_bot(bot_id)
            if not bot:
                return None
            currently_paused = bool(bot.is_paused or bot.status == "paused")
            target_paused = (not currently_paused) if paused is None else bool(paused)
            if target_paused == currently_paused:
                # R1-P1-1: Upgrading a recoverable system cooldown pause to explicit user pause MUST NOT early-return!
                if target_paused and bot.pause_reason != "user":
                    self._pause_bot_resources(bot, "使用者將冷卻暫停改為永久暫停，自動撤銷在途掛單與補償單")
                    bot = self.db.get_bot(bot_id) or bot
                    bot.is_paused = True
                    bot.status = "paused"
                    bot.pause_reason = "user"
                    bot.auto_resume_at = None
                    self._untradable_rth_since.pop(bot.id, None)
                    self.db.save_bot(bot)
                    self._emit("bot_updated", bot.model_dump())
                    return bot
                # Already in desired permanent state -> idempotent no-op!
                bot.is_paused = currently_paused
                if currently_paused:
                    bot.status = "paused"
                    self._untradable_rth_since.pop(bot.id, None)
                return bot
            if not target_paused:
                if bot.custom_etf_id:
                    self._load_bot_etf(bot.custom_etf_id)  # the ETF may have been deleted while this bot was paused
                if bot.pause_reason == "corporate_action" and bot.buy_pause_reason != "corporate_action":
                    bot.corporate_action_note = ""
                bot.is_paused = False
                bot.pause_reason = None
                bot.auto_resume_at = None
                bot.auto_recovery_attempts = 0
                bot.consecutive_rejects = 0
                bot.reject_backoff_until = None
                bot.sell_consecutive_rejects = 0
                bot.sell_reject_backoff_until = None
                self._reset_bot_tier3_reprice_state(bot, clear_attempts=True, preserve_anchor=False)
                self._reset_tier3_resting_order_reprice_cap(bot)
                self._clear_user_holds(bot)
                self._untradable_rth_since.pop(bot.id, None)
                bot.status = self._derive_active_bot_status(bot)
            else:
                self._pause_bot_resources(bot, "使用者暫停機器人，自動撤銷在途掛單與補償單")
                bot = self.db.get_bot(bot_id) or bot
                bot.is_paused = True
                bot.status = "paused"
                bot.pause_reason = "user"
                bot.auto_resume_at = None
                self._untradable_rth_since.pop(bot.id, None)
            self.db.save_bot(bot)
            self._emit("bot_updated", bot.model_dump())
            return bot

    def _check_transfer_prices(self, symbol: str, bot_id: str | None, custom_etf_id: str | None = None) -> None:
        for row in self.db.list_recent_and_unresolved_orders(0):
            if not row.tentative_fill_price or row.symbol != symbol:
                continue
            if not row.bot_id or row.leg_type == "spot" or row.bot_id in (bot_id, custom_etf_id):
                raise ValueError(f"{symbol} 仍有成交價格待確認，請先核對帳款再轉移。")

    def _merge_into_manual(self, owner: BotConfig | CustomETFConstituent, shares: int, *,
                           bot_id: str | None = None, custom_etf_id: str | None = None) -> ManualPosition:
        """Called in the same transaction as removing shares from the original owner."""
        symbol = owner.symbol
        self._check_transfer_prices(symbol, bot_id, custom_etf_id)
        pos = self.db.get_manual_position(symbol)
        previous = pos.shares if pos else 0
        gross = cents(held_gross(pos, previous), held_gross(owner, shares))
        basis = cents(pos.total_cost_basis if pos else 0, owner.total_cost_basis or allocate(owner.avg_cost, shares))
        combined = ManualPosition(
            symbol=symbol, shares=previous + shares, pure_cost=gross,
            avg_cost=cents(allocate(gross, 1, previous + shares)), total_cost_basis=basis,
            realized_pnl_usd=pos.realized_pnl_usd if pos else 0,
        )
        self.db.save_manual_position(combined)
        self.db.record_transfer_checkpoint(f"manual_transfer_ckpt:{symbol}", combined.shares, basis, gross)
        if self.market == "TW":
            locked = self._t0_locked(bot_id=bot_id, custom_etf_id=custom_etf_id, symbol=symbol)
            if locked:
                locks = self._manual_transfer_locks()
                locks[symbol] = locks.get(symbol, 0) + min(shares, locked)
                self.db.set_kv("manual_t0_transferred_locks", json.dumps({"date": self._tw_today(), "by_symbol": locks}))
        return combined

    def _refresh_cost_tiers(self, bot: BotConfig) -> None:
        if bot.strategy_type == "wide_grid":
            bot.tp_tiers = compute_tp_tiers(
                total_shares=bot.total_shares, avg_cost=bot.avg_cost, tp1_pct=bot.tp1_pct,
                tp2_pct=bot.tp2_pct, trailing_stop_pct=bot.trailing_stop_pct,
                trailing_high_price=bot.trailing_high_price, trailing_armed=bot.trailing_armed,
                existing_tiers=bot.tp_tiers if bot.total_shares else None, market=self.market, symbol=bot.symbol,
            )

    def _save_transferred_bot(self, bot: BotConfig) -> None:
        if not bot.is_paused:
            bot.status = self._derive_active_bot_status(bot)
        self._refresh_cost_tiers(bot)
        self.db.save_bot(bot)
        self.db.record_transfer_checkpoint(
            f"bot_transfer_ckpt:{bot.id}:{bot.cycle_count}", bot.total_shares, bot.total_cost_basis, bot.pure_cost or 0,
        )

    def transfer_bot_shares_to_manual(self, bot_id: str) -> dict[str, Any]:
        with self._mutation_lock("transfer_bot_shares_to_manual"), self.db.atomic():
            bot = self.db.get_bot_checked(bot_id)
            if not bot or bot.custom_etf_id or not bot.total_shares:
                raise ValueError("找不到可轉移的單一標的機器人持股")
            if self._get_reserved_bot_sell_shares(bot_id):
                raise ValueError("機器人仍有在途賣出委託，禁止轉移持股")
            moved = bot.total_shares
            pos = self._merge_into_manual(bot, moved, bot_id=bot.id)
            bot.total_shares = 0
            bot.total_cost_basis = bot.avg_cost = 0
            bot.pure_cost = None
            self._save_transferred_bot(bot)
        result = {"symbol": bot.symbol, "transferred_shares": moved, "manual_shares": pos.shares}
        self._emit("pool_transfer", result)
        return result

    def transfer_manual_shares_to_bot(self, bot_id: str, shares: int) -> dict[str, Any]:
        with self._mutation_lock("transfer_manual_shares_to_bot"), self.db.atomic():
            bot = self.db.get_bot_checked(bot_id)
            if not bot or bot.custom_etf_id or type(shares) is not int or shares <= 0:
                raise ValueError("請選擇單一標的機器人並輸入正整數股數")
            self._check_transfer_prices(bot.symbol, bot.id)
            pos = self.db.get_manual_position(bot.symbol)
            if not pos:
                raise ValueError("找不到手動現股部位")
            free = pos.shares - self._get_reserved_manual_sell_shares(bot.symbol)
            if self.market == "TW":
                free = self._t1_cap(max(0, free - self._t0_locked(manual=True, symbol=bot.symbol)), bot.symbol)
            if shares > free:
                raise ValueError("手動可轉移股數不足")
            source = held_gross(pos, pos.shares)
            moved = allocate(source, shares, pos.shares)
            basis = (allocate(pos.total_cost_basis, shares, pos.shares) if pos.total_cost_basis
                     else allocate(pos.avg_cost, shares))
            bot.pure_cost = cents(held_gross(bot, bot.total_shares), moved)
            bot.total_shares += shares
            bot.avg_cost = cents(allocate(bot.pure_cost, 1, bot.total_shares))
            bot.total_cost_basis = cents(bot.total_cost_basis, basis)
            self._save_transferred_bot(bot)
            pos.shares -= shares
            pos.pure_cost = cents(source, -moved)
            pos.total_cost_basis = max(0, cents(pos.total_cost_basis, -basis))
            if pos.shares:
                pos.avg_cost = cents(allocate(pos.pure_cost, 1, pos.shares))
                self.db.save_manual_position(pos)
            else:
                self.db.delete_manual_position(pos.symbol)
            self.db.record_transfer_checkpoint(
                f"manual_transfer_ckpt:{pos.symbol}", pos.shares, pos.total_cost_basis, pos.pure_cost,
            )
        result = {"symbol": bot.symbol, "transferred_shares": shares, "bot_shares": bot.total_shares}
        self._emit("pool_transfer", result)
        return result

    def delete_bot(self, bot_id: str, transfer_shares_to_manual: bool = False) -> bool:
        """P0-10 Safe Delete:
        1) Sync fills & cancel all staged/open orders.
        2) REFUSE deletion if ANY unconfirmed/open/needs_review order still exists!
        3) REFUSE deletion if bot still holds shares UNLESS `transfer_shares_to_manual=True` (transfers into manual_positions!).
        """
        with self._mutation_lock("delete_bot"):
            bot = self.db.get_bot(bot_id)
            if not bot:
                return False
            # 1) Sync latest fills first so we never drop an already-filled order
            self.sync_broker_orders()
            bot = self.db.get_bot(bot_id) or bot
            # 2) Attempt to cancel all staged or open broker orders linked to this bot
            self._withdraw_bot_staged_orders(bot, "刪除機器人，自動撤銷預掛單")
            for o in self.db.list_open_orders():
                if o.bot_id == bot_id:
                    self._request_cancel_order(o, "刪除機器人自動撤單")

            # 3) Re-verify ZERO open or needs_review orders remain for this bot!
            remaining_open = [o for o in self.db.list_open_orders() if o.bot_id == bot_id]
            remaining_review = self.db.list_needs_review_orders(bot_id=bot_id)
            if remaining_open or remaining_review:
                ids = ", ".join((o.broker_order_id or o.id) for o in (remaining_open + remaining_review))
                raise ValueError(
                    f"機器人仍有 {len(remaining_open) + len(remaining_review)} 筆未確認撤銷／待核對委託（{ids}），禁止刪除！請待券商確認撤單或成交後再刪。"
                )

            # 4) Re-read bot after sync/cancel and guard existing holdings!
            bot = self.db.get_bot(bot_id) or bot
            if bot.total_shares > 0 and not transfer_shares_to_manual:
                if bot.custom_etf_id:
                    held_txt = "、".join(f"{c.symbol} {c.shares} 股" for c in bot.etf_constituents if c.shares > 0)
                    raise ValueError(
                        f"自組 ETF 機器人仍持有成分股（{held_txt}），禁止直接刪除以免庫存孤兒化；請先全數賣出，或選擇「將持股轉入手動現股」後再刪除。"
                    )
                raise ValueError(
                    f"機器人仍持有 {bot.total_shares} 股 {bot.symbol}（均價 {self._cur()}{bot.avg_cost:.2f}），禁止直接刪除以免庫存孤兒化；請先全數賣出，或選擇「將持股轉入手動現股」後再刪除。"
                )

            with self.db.atomic():
                if bot.custom_etf_id and transfer_shares_to_manual:
                    self._transfer_etf_bot_shares_to_manual(bot)
                elif bot.total_shares > 0 and transfer_shares_to_manual:
                    self._merge_into_manual(bot, bot.total_shares, bot_id=bot.id)
                self.db.cancel_compensation_orders_for_bot(bot_id, "機器人已刪除，自動取消排隊補償單")
                deleted = self.db.delete_bot(bot_id)

            if deleted:
                self._untradable_rth_since.pop(bot_id, None)
                self._untradable_rth_last_alert.pop(bot_id, None)
                self._emit("bot_deleted", {"bot_id": bot_id, "transferred_to_manual": transfer_shares_to_manual})
            return deleted

    def _broker_supports_live_balance_check(self) -> bool:
        if self._uses_simulated_cash():
            return False
        try:
            return bool(self.broker.supports_live_balance_check())
        except Exception:
            return False

    def _invalidate_live_balance_cache(self, *, clear_post_snap: bool = False) -> None:
        """Clear cached live broker balance so the next BUY check refreshes directly from broker API.
        Preserves tracked post-snapshot submitted BUY orders across normal refreshes unless `clear_post_snap=True`
        (account switch / ledger reset), preventing eventual-consistency double-spending!
        """
        with self._bal_cache_lock:
            self._bal_cache_gen += 1
            self._live_balance_cache = None
            self._live_balance_unverified_cache = None
            self._live_balance_fail_until_mono = 0.0
            if clear_post_snap:
                self._post_bal_snap_buy_orders.clear()
                self._last_observed_broker_avail = None
                self._last_observed_broker_earmark = None

    def _get_recent_unsettled_fill_cashflows_usd(
        self,
        *,
        now_utc: Optional[datetime] = None,
        buy_extra_business_days: int = 0,
        buy_extra_calendar_days: int = 0,
    ) -> tuple[float, float]:
        """R3 P1-1 / P2-1 / P2-2 & R4 P2-2: Return `(unsettled_buy_net_usd, unsettled_sell_net_usd)` from
        persisted `order_fills` using exact per-fill US bank/DTCC T+1 settlement dates (skipping weekends,
        NYSE holidays, Columbus Day & Veterans Day).
        - BUY fills stay unsettled through `settle_date` (`+ buy_extra_business_days` + `buy_extra_calendar_days`
          for Taiwan bank holidays / Lunar New Year posting margin on upward cash sync guards).
        - SELL fills stay unsettled ONLY strictly before T+1 settlement date (`now_et_date < settle_date`) so
          settled sales NEVER grant stale credit that masks withdrawals or false-blocks settled buys!
        - NEVER swallows DB errors (fail-closed): callers treat query errors as unavailable / refuse sync!
        """
        if self._is_paper_broker():
            return 0.0, 0.0
        ref_now = now_utc or _utc_now()
        if ref_now.tzinfo is None:
            ref_now = ref_now.replace(tzinfo=timezone.utc)
        if self.market == "TW":
            rows = tw_settlement.settlement_fills(self.db, ref_now)
        else:
            lookback_days = max(14, 7 + max(int(buy_extra_calendar_days), 0))
            rows = self.db.list_recent_order_fills((ref_now - timedelta(days=lookback_days)).isoformat())
        buy_net = 0.0
        sell_net = 0.0
        unsettled_fn = (
            is_tw_equity_fill_unsettled if self.market == "TW" else is_us_equity_fill_unsettled
        )
        for row in rows:
            act = str(row.get("action") or "").upper()
            if act not in ("BUY", "SELL"):
                continue
            if not unsettled_fn(
                str(row.get("created_at") or ""),
                act,
                now_utc=ref_now,
                buy_extra_business_days=buy_extra_business_days,
                buy_extra_calendar_days=buy_extra_calendar_days,
            ):
                continue
            g = float(row.get("notional_usd") or 0.0)
            f = float(row.get("fee_usd") or 0.0)
            if act == "BUY":
                buy_net += g + f
            else:
                sell_net += (g - f) if self.market == "TW" else max(g - f, 0.0)
        return round(buy_net, 2), round(sell_net, 2)

    def _tw_unsettled_fee_rebate_budget_by_date(
        self,
        settings: AppSettings,
        *,
        now_utc: Optional[datetime] = None,
        covered_buys: Optional[set[str]] = None,
        past_only: bool = False,
        balance: Optional[BrokerAccountBalance] = None,
    ) -> tuple[dict[str, float], Optional[dict[str, float]]]:
        """Track commission gaps by TW trade date until verified or absorbed, even after T+2.

        Returns `absorbed=None` if `kv_store['tw_fee_rebate_absorbed']` is corrupt (fail-closed).
        """
        exact = covered_buys is not None
        if self.market != "TW" or self._is_paper_broker() or (not exact and self._uses_simulated_cash()):
            return {}, {}
        ref_now = now_utc or self._now_utc()
        if ref_now.tzinfo is None:
            ref_now = ref_now.replace(tzinfo=timezone.utc)
        today = ref_now.astimezone(TW_TZ).date()
        posted = tw_settlement.posted_dates(balance, today) if balance and balance.settlement_rows else None
        rows = tw_settlement.settlement_fills(self.db, ref_now, include_past=True)
        discount = max(min(float(getattr(settings, "tw_fee_discount", 0.2) or 0.0), 1.0), 0.0)
        budget_by_date: dict[str, float] = {}
        for row in rows:
            act = str(row.get("action") or "").upper()
            if act not in ("BUY", "SELL"):
                continue
            created_iso = str(row.get("created_at") or "")
            day = row["settlement"]
            if covered_buys and row["order_id"] in covered_buys:
                continue
            past = day is not None and day < today
            if past_only and not past:
                continue
            if day is None and (act != "BUY" or posted is not None):
                continue
            if posted is not None and day > today and day not in posted:
                continue
            try:
                dt = datetime.fromisoformat(created_iso.replace("Z", "+00:00"))
                if dt.tzinfo is None:
                    dt = dt.replace(tzinfo=timezone.utc)
                trade_d = dt.astimezone(TW_TZ).date().isoformat()
            except Exception:
                continue
            notional = max(float(row.get("notional_usd") or 0.0), 0.0)
            recorded_fee = max(float(row.get("fee_usd") or 0.0), 0.0)
            min_fee = row["minimum"]
            statutory_fee = row["commission"]
            if act == "BUY":
                recorded_comm = recorded_fee
            elif (exact or past) and row.get("symbol"):
                tax = tw_sale_tax(row["symbol"], notional, settings.tw_stock_tax_rate_pct, settings.tw_etf_tax_rate_pct)
                recorded_comm = max(0, cents(recorded_fee, -tax))
            else:
                # SELL fee_usd includes securities transaction tax; compare against estimated discounted commission
                recorded_comm = max(
                    float(int((Decimal(str(notional)) * Decimal("1425") * Decimal(str(discount))) // Decimal("1000000"))),
                    min_fee,
                )
            # +1.0 TWD per fill covers broker integer-TWD notional/fee floor rounding (e.g. 7243.5 -> 7243)
            row_cap = cents(max(statutory_fee - recorded_comm, 0.0), 0 if exact or past else 1)
            budget_by_date[trade_d] = round(budget_by_date.get(trade_d, 0.0) + row_cap, 2)

        absorbed: dict[str, float] = {}
        raw_kv = self.db.get_kv("tw_fee_rebate_absorbed")
        if raw_kv:
            try:
                parsed = json.loads(raw_kv)
                if not isinstance(parsed, dict):
                    logger.warning("Corrupt tw_fee_rebate_absorbed KV (not object); failing closed")
                    return budget_by_date, None
                for d_key, val in parsed.items():
                    fval = float(val)
                    if not math.isfinite(fval) or fval < 0:
                        logger.warning("Corrupt tw_fee_rebate_absorbed KV value for %s; failing closed", d_key)
                        return budget_by_date, None
                    if fval > 0:  # A filtered read must retain amounts already absorbed on other dates.
                        absorbed[str(d_key)] = round(fval, 2)
            except Exception:
                logger.warning("Corrupt tw_fee_rebate_absorbed KV JSON; failing closed")
                return budget_by_date, None
        return budget_by_date, absorbed

    def _consume_tw_fee_rebate_budget(
        self,
        shortfall: float,
        budget_by_date: dict[str, float],
        absorbed: dict[str, float],
    ) -> bool:
        """Atomically allocate `shortfall` against remaining per-date TW monthly-rebate fee cap
        and persist `kv_store['tw_fee_rebate_absorbed']` BEFORE adjusting pools (fail-closed)."""
        left = int(allocate(shortfall) * 100)
        if left <= 0:
            return False
        updated = dict(absorbed)
        for day in sorted(budget_by_date):
            paid = int(allocate(updated.get(day, 0)) * 100)
            room = int(allocate(budget_by_date[day]) * 100) - paid
            if room > 0:
                take = min(room, left)
                updated[day] = cents(allocate(paid + take, 1, 100))
                left -= take
                if not left:
                    break
        if left:
            return False
        self.db.set_kv("tw_fee_rebate_absorbed", json.dumps(updated, sort_keys=True))
        return True

    def _mark_past_tw_fee_rebates_absorbed(self, settings, now):
        """A clean bank reconciliation closes only settlement dates strictly before today."""
        with self.db.atomic():
            gaps, paid = self._tw_unsettled_fee_rebate_budget_by_date(
                settings, now_utc=now, past_only=True)
            if paid is None:
                return
            changed = {day: gap for day, gap in gaps.items() if gap > paid.get(day, 0)}
            if changed:
                self.db.set_kv("tw_fee_rebate_absorbed", json.dumps({**paid, **changed}, sort_keys=True))

    def _save_aligned_cash(self, pools, prev_cash, confirm):
        """Keep the verified cash decrease and any absorbed commission in one transaction."""
        with self.db.atomic():
            if self.market == "TW" and pools.broker_cash_usd < prev_cash:
                gaps, paid = self._tw_unsettled_fee_rebate_budget_by_date(
                    self.db.get_settings(), now_utc=self._now_utc(), covered_buys=set())
                if paid is not None:
                    available = cents(*(max(0, cents(v, -paid.get(d, 0))) for d, v in gaps.items()))
                    self._consume_tw_fee_rebate_budget(
                        min(available, cents(prev_cash, -pools.broker_cash_usd)), gaps, paid)
            return self.db.save_pools(pools, confirm_balance=confirm)

    def _seed_live_balance_cache(
        self,
        bal: Optional[BrokerAccountBalance],
        *,
        expected_gen: Optional[int] = None,
        read_only: bool = False,
    ) -> None:
        """Seed short-lived live broker USD balance cache under `_bal_cache_lock` (P2-1 / R3 P2-4).
        - NEVER seeds unverified balances (`settlement_verified=False`) so failure cache is never cleared!
        - Uses generation check so a slow read-only preview can NEVER overwrite a newer balance!
        - Reconciles `_post_bal_snap_buy_orders` via incremental drop + `total - avail` earmark increase
          (P1-2 / P1-3 / R2 P2-A): keeps filled orders as `closed_pending_drop=True` with their ORIGINAL
          held amount so a lagging drop for a filled order is absorbed by itself and NEVER prematurely
          releases a later open BUY order!
        """
        if bal is None or (bal.currency or "").upper() != self.currency:
            return
        if not bal.settlement_verified:
            return
        try:
            avail = float(bal.available_cash_usd)
            tot = float(bal.total_cash_usd) if bal.total_cash_usd is not None else None
        except Exception:
            return
        if not math.isfinite(avail) or (tot is not None and not math.isfinite(tot)):
            return

        now_m = time.monotonic()
        with self._bal_cache_lock:
            if expected_gen is not None and expected_gen != self._bal_cache_gen:
                return
            self._live_balance_cache = (now_m, bal)
            self._live_balance_unverified_cache = None
            self._live_balance_fail_until_mono = 0.0
            if read_only:
                return

            prev_avail = self._last_observed_broker_avail
            prev_earmark = self._last_observed_broker_earmark
            new_earmark = max(tot - avail, 0.0) if tot is not None else None

            if self._post_bal_snap_buy_orders:
                incremental_drop = max(prev_avail - avail, 0.0) if prev_avail is not None else 0.0
                earmark_increase = (
                    max(new_earmark - prev_earmark, 0.0)
                    if (new_earmark is not None and prev_earmark is not None)
                    else (new_earmark if (new_earmark is not None and prev_earmark is None) else 0.0)
                )
                effective_credit = max(incremental_drop, earmark_increase)

                remaining: dict[str, dict[str, Any]] = {}
                for oid, meta in list(self._post_bal_snap_buy_orders.items()):
                    rec_avail = meta.get("recorded_at_avail")
                    est_gross = float(meta.get("est_gross") or 0.0)
                    est_net = float(meta.get("est_net") or est_gross)
                    sub_ts = float(meta.get("submit_mono") or now_m)
                    is_closed_pending = bool(meta.get("closed_pending_drop"))
                    if rec_avail is None:
                        if new_earmark is not None and effective_credit >= max(est_gross - 0.05, 0.0):
                            effective_credit = max(
                                effective_credit - (est_net if effective_credit >= est_net - 0.05 else est_gross),
                                0.0,
                            )
                            continue
                        if is_closed_pending and (now_m - sub_ts) >= 60.0:
                            continue
                        updated_meta = dict(meta)
                        updated_meta["recorded_at_avail"] = avail
                        remaining[oid] = updated_meta
                        continue

                    if effective_credit >= max(est_gross - 0.05, 0.0):
                        deduct = est_net if effective_credit >= est_net - 0.05 else est_gross
                        effective_credit = max(effective_credit - deduct, 0.0)
                        continue

                    if is_closed_pending and (now_m - sub_ts) >= 60.0:
                        continue

                    if (not is_closed_pending) and (now_m - sub_ts) >= 30.0 and (
                        tot is not None or abs(avail - float(rec_avail)) > 0.05
                    ):
                        continue

                    remaining[oid] = meta
                self._post_bal_snap_buy_orders = remaining

            self._last_observed_broker_avail = avail
            self._last_observed_broker_earmark = new_earmark

    def _get_live_broker_balance_cached(
        self,
        force_refresh: bool = False,
        *,
        read_only: bool = False,
        respect_fail_cache: bool = True,
    ) -> tuple[Optional[BrokerAccountBalance], str]:
        """Fetch live broker USD balance with short TTL cache (P0-1 / R2 P2-D negative failure cache;
        P2-1 lock-free I/O; P2-5 preserves finite negative balances as valid confirmed zero buying power!).
        Only direct interactive user actions pass `respect_fail_cache=False` so automated ticks/compensations
        NEVER repeatedly stall `_engine_lock` on a hanging balance endpoint and delay SELL / trailing stops!
        """
        if self._is_paper_broker():
            return None, "paper"
        if self._uses_simulated_cash():
            return None, "simulated"
        now_m = time.monotonic()
        with self._bal_cache_lock:
            if not force_refresh and self._live_balance_cache is not None:
                ts_m, cached_bal = self._live_balance_cache
                if (now_m - ts_m) < self._live_balance_cache_ttl_sec:
                    return cached_bal, "cached"
            if (not force_refresh or respect_fail_cache) and now_m < self._live_balance_fail_until_mono:
                # R4 P2-1: Return cached unverified balance (when `account_balance()` succeeded but
                # `settlements()` failed) so non-strict mode STILL respects the confirmed low cash
                # while strict mode still rejects `settlement_verified=False` — with 0 extra network calls!
                if self._live_balance_unverified_cache is not None:
                    return self._live_balance_unverified_cache, "cached_unverified"
                return None, "unavailable"
            fetch_gen = self._bal_cache_gen

        try:
            bal = self.broker.get_account_balance()
        except Exception as exc:
            logger.warning("Live broker get_account_balance failed during buy cash gate: %s", exc)
            with self._bal_cache_lock:
                self._live_balance_unverified_cache = None
                self._live_balance_fail_until_mono = time.monotonic() + self._live_balance_fail_ttl_sec
            return None, "unavailable"
        if bal is None:
            with self._bal_cache_lock:
                self._live_balance_unverified_cache = None
                self._live_balance_fail_until_mono = time.monotonic() + self._live_balance_fail_ttl_sec
            return None, "unavailable"
        if (bal.currency or "").upper() != self.currency:
            logger.warning(
                "Rejecting mismatched broker balance currency=%r (expected %s) in anti-default buy cash gate",
                bal.currency,
                self.currency,
            )
            with self._bal_cache_lock:
                self._live_balance_unverified_cache = None
                self._live_balance_fail_until_mono = time.monotonic() + self._live_balance_fail_ttl_sec
            return None, "unavailable"
        try:
            avail = float(bal.available_cash_usd)
            tot = float(bal.total_cash_usd) if bal.total_cash_usd is not None else None
            pend = float(bal.pending_settlement_usd or 0.0)
            pay = float(bal.pending_payable_usd or 0.0)
            recv = float(bal.pending_receivable_usd or 0.0)
        except Exception:
            with self._bal_cache_lock:
                self._live_balance_unverified_cache = None
                self._live_balance_fail_until_mono = time.monotonic() + self._live_balance_fail_ttl_sec
            return None, "unavailable"
        if (
            not math.isfinite(avail)
            or (tot is not None and not math.isfinite(tot))
            or not math.isfinite(pend)
            or not math.isfinite(pay)
            or not math.isfinite(recv)
        ):
            logger.warning("Rejecting non-finite broker balance payload in buy cash gate: %r", bal)
            with self._bal_cache_lock:
                self._live_balance_unverified_cache = None
                self._live_balance_fail_until_mono = time.monotonic() + self._live_balance_fail_ttl_sec
            return None, "unavailable"
        if not bal.settlement_verified:
            # R3 P2-4 / R4 P2-1: Engage 10s negative failure cache AND retain the confirmed USD balance
            # in `_live_balance_unverified_cache` so strict mode fails closed with 1 call/10s AND
            # non-strict mode STILL enforces the confirmed low balance across all bots in the tick!
            with self._bal_cache_lock:
                self._live_balance_cache = None
                self._live_balance_unverified_cache = bal
                self._live_balance_fail_until_mono = time.monotonic() + self._live_balance_fail_ttl_sec
            return bal, "live"
        self._seed_live_balance_cache(bal, expected_gen=fetch_gen, read_only=read_only)
        return bal, "live"

    def _remaining_us_buy_reserve(self, order, extra_monthly_vol=0.0):
        qty = max(order.quantity - order.filled_quantity, 0)
        gross = cents(allocate(order.limit_price, qty))
        return cents(UsBuyBook(self, [(order, gross, False)], extra_monthly_vol).total)

    def _get_buy_reservations(self, *args, **kwargs) -> tuple[float, float, float]:
        total, unconfirmed, gross, _ = self._buy_reservation_details(*args, **kwargs)
        return total, unconfirmed, gross

    def _buy_reservation_details(
        self,
        exclude_order_id: Optional[str] = None,
        exclude_comp_id: Optional[str] = None,
        exclude_comp_ids: Optional[set[str]] = None,
        exclude_staged_bot_leg: Optional[tuple[str, int]] = None,
        *,
        read_only: bool = False,
    ) -> tuple[float, float, float, Optional[UsBuyBook]]:
        """Return total and unconfirmed reserves, gross volume and the US fee inputs for a candidate.
        - `exclude_comp_ids` (R2 P2-B): excludes later queued compensations in FIFO processing so deferred
          items NEVER deadlock each other!
        - `closed_pending_drop` entries (R2 P2-A) stay in `_post_bal_snap_buy_orders` for drop absorption
          only and are NOT counted as open reservations.
        """
        reserved_all = 0.0
        reserved_unconf = 0.0
        running_extra_vol = 0.0
        us_buys = []
        open_orders = self.db.list_reserved_orders()
        open_order_ids = {o.id for o in open_orders}
        now_m = time.monotonic()
        with self._bal_cache_lock:
            if not read_only and self._post_bal_snap_buy_orders:
                stale_oids = [
                    oid
                    for oid, meta in list(self._post_bal_snap_buy_orders.items())
                    if (
                        (not meta.get("closed_pending_drop") and oid not in open_order_ids)
                        or (meta.get("closed_pending_drop") and (now_m - float(meta.get("submit_mono") or now_m)) >= 60.0)
                    )
                ]
                for oid in stale_oids:
                    self._post_bal_snap_buy_orders.pop(oid, None)
            post_snap_ids = {
                oid
                for oid, meta in self._post_bal_snap_buy_orders.items()
                if not meta.get("closed_pending_drop")
            }
        excluded_comps: set[str] = set(exclude_comp_ids or ())
        if exclude_comp_id:
            excluded_comps.add(exclude_comp_id)
        tracked_ids: set[str] = set()
        for o in open_orders:
            if o.broker_order_id:
                tracked_ids.add(o.broker_order_id)
            tracked_ids.add(o.id)
            if exclude_order_id and (o.id == exclude_order_id or o.broker_order_id == exclude_order_id):
                continue
            if o.action == "BUY":
                rem = max(o.quantity - o.filled_quantity, 0)
                if rem > 0:
                    gross = cents(allocate(o.limit_price, rem))
                    running_extra_vol = cents(running_extra_vol, gross)
                    unconfirmed = o.status in ("pending_submit", "unknown", "needs_review") or o.id in post_snap_ids
                    if self.market == "US":
                        us_buys.append((o, gross, unconfirmed))
                        continue
                    reserve = tw_settlement.remaining_buy_reserve(self, o, o.limit_price)
                    reserved_all += reserve
                    if unconfirmed:
                        reserved_unconf += reserve
        for b in self.db.list_bots_safe()[0]:
            if b.custom_etf_id:
                continue  # fully covered by its child orders above and queue rows below
            for tr in b.tranches:
                if tr.status in ("staged", "submitted", "cancel_pending", "unknown"):
                    if exclude_staged_bot_leg and (b.id, tr.index) == exclude_staged_bot_leg:
                        continue
                    if tr.staged_order_id and tr.staged_order_id in tracked_ids:
                        continue
                    rem = max(tr.planned_shares - tr.filled_shares, 0)
                    if rem > 0:
                        if self.market == "US":
                            gross = cents(allocate(tr.trigger_price, rem))
                            running_extra_vol = cents(running_extra_vol, gross)
                            us_buys.append((None, gross, tr.status in ("staged", "unknown")))
                            continue
                        f = self._calc_fees(
                            "BUY", rem, tr.trigger_price, extra_monthly_vol_usd=running_extra_vol, symbol=b.symbol
                        )
                        running_extra_vol += f.gross_order_value_usd
                        reserved_all += f.buy_cash_reserve_net
                        if tr.status in ("staged", "unknown"):
                            reserved_unconf += f.buy_cash_reserve_net
        active_comps = (
            self.db.list_compensation_orders(status="queued")
            + self.db.list_compensation_orders(status="processing")
        )
        active_comps.sort(key=lambda c: (c.created_at or "", c.id))
        for comp in active_comps:
            if comp.id in excluded_comps:
                continue
            # R3 P2-3: Unaffordable BUY compensations deferred for `insufficient_cash` release their
            # reservation so affordable items, bots, spot & ETF BUYs are NOT starved all day!
            # (Deferred items still pass the FULL anti-default hard gate before any submission.)
            if comp.cash_deferred and comp.status != "processing":
                continue
            if comp.action == "BUY" and comp.quantity > 0:
                if comp.budget_cap_usd > 0:
                    c_amt = float(comp.budget_cap_usd)
                    if comp.original_trigger_price > 0:
                        est_px = round(
                            comp.original_trigger_price
                            * (1.0 + max(float(comp.slippage_limit_pct or 0.0), 0.0) / 100.0),
                            2,
                        )
                        if comp.max_buy_limit_price and comp.max_buy_limit_price > 0:
                            est_px = min(est_px, round(float(comp.max_buy_limit_price), 2))
                        est_gross = min(round(comp.quantity * est_px, 2), c_amt)
                    else:
                        est_gross = c_amt
                    running_extra_vol += max(est_gross, 0.0)
                elif comp.original_trigger_price > 0:
                    if self.market == "US":
                        gross = cents(allocate(comp.original_trigger_price, comp.quantity))
                        running_extra_vol = cents(running_extra_vol, gross)
                        us_buys.append((None, gross, True))
                        continue
                    f_comp = self._calc_fees(
                        "BUY",
                        comp.quantity,
                        comp.original_trigger_price,
                        extra_monthly_vol_usd=running_extra_vol,
                        symbol=comp.symbol,
                    )
                    c_amt = f_comp.buy_cash_reserve_net
                    running_extra_vol += f_comp.gross_order_value_usd
                else:
                    c_amt = 0.0
                reserved_all += c_amt
                reserved_unconf += c_amt
        book = None
        if self.market == "US" and running_extra_vol > 0:
            # Explicit budgets already reserve their net cash. Only their estimated
            # gross competes with the remaining orders for monthly volume.
            budget_volume = cents(running_extra_vol, *(-gross for _, gross, _ in us_buys))
            book = UsBuyBook(self, us_buys, budget_volume)
            reserved_all = cents(reserved_all, book.total)
            reserved_unconf = cents(reserved_unconf, book.local)
        return cents(reserved_all), cents(reserved_unconf), cents(running_extra_vol), book

    def _get_staged_buy_reserved_usd(self, exclude_comp_id: Optional[str] = None) -> float:
        """Total USD currently reserved by open/pending/unknown/needs_review BUY orders, staged legs & BUY comps."""
        reserved_all, _, _ = self._get_buy_reservations(exclude_comp_id=exclude_comp_id, read_only=True)
        return reserved_all

    def _get_free_broker_cash_usd(self, exclude_comp_id: Optional[str] = None) -> float:
        """Local ledger free USD cash (after deducting all open/staged/unknown/queued BUY reservations)."""
        pools = self.db.get_pools()
        return round(
            max(pools.broker_cash_usd - self._get_staged_buy_reserved_usd(exclude_comp_id=exclude_comp_id), 0.0),
            2,
        )

    def _has_active_cash_deficit_mismatch(self) -> bool:
        """R2 P2-D / R4 P3-2: Only report active deficit mismatch when adjusted shortfall exceeds
        material `hard_lock_tol` so minor ADR/fee drifts or unposted T+1 fills do NOT force balance
        refreshes on every bot tick!
        """
        cash_r = self._last_reconciliation.get("cash") or {}
        if not (cash_r.get("supported") and cash_r.get("status") == "mismatch"):
            return False
        diff_raw = (
            cash_r.get("adjusted_diff_usd")
            if cash_r.get("adjusted_diff_usd") is not None
            else cash_r.get("diff_usd")
        )
        diff_usd = float(diff_raw or 0.0)
        if diff_usd >= 0.0:
            return False
        local_exp = float(cash_r.get("local_expected_broker_usd") or 0.0)
        tol = max(float(cash_r.get("tolerance_usd") or 1.0), 0.01)
        hard_lock_tol = max(tol, 25.0, round(local_exp * 0.001, 2))
        return diff_usd < -hard_lock_tol

    def _has_cash_block_state(self) -> bool:
        """Any account-level block or per-order insufficient-cash notice (C++ `CashBlockState::has_any`)."""
        return bool(self._cash_block_active or self._blocked_buy_requirements or self._insufficient_buy_requirements)

    def _prune_expired_blocked_requirements(self, ttl_sec: float = 120.0) -> None:
        """R2 P2-C / R3 P3-2 / R4 P3-1: Expire stale blocked BUY requirements not refreshed within 2 minutes.
        - Emits a neutral `buy_cash_block_expired` event (NEVER `buy_cash_recovered`, since funds/API were NOT
          re-checked!) and does NOT clear `_last_cash_block_alert_mono` (preventing block/expire ping-pong while
          an API outage persists!).
        - Pushes Telegram notification ONLY when a block alert was actually sent (`_cash_block_alert_notified`).
        """
        now_m = time.monotonic()
        emit_ev: Optional[dict[str, Any]] = None
        push_tg = False
        with self._bal_cache_lock:
            if not self._blocked_buy_requirements and not self._insufficient_buy_requirements:
                return
            fresh: dict[str, tuple[float, str, float]] = {
                k: v
                for k, v in self._blocked_buy_requirements.items()
                if (now_m - v[2]) < ttl_sec
            }
            self._blocked_buy_requirements = fresh
            self._insufficient_buy_requirements = {
                k: v
                for k, v in self._insufficient_buy_requirements.items()
                if (now_m - v[2]) < ttl_sec
            }
            if not fresh:
                self._cash_block_active = False
                self._last_cash_block_reason = ""
            if not self._has_cash_block_state():
                emit_ev = {
                    "event": "buy_cash_block_expired",
                    "reason": f"先前攔截的買進需求已逾時且未再觸發（尚未重新確認{self._pool_zh()}餘額；下次買進前仍會執行防違約檢查）。",
                }
                push_tg = bool(self._cash_block_alert_notified)
                self._cash_block_alert_notified = False
        if emit_ev is not None:
            self._emit("buy_cash_block_expired", emit_ev)
            if push_tg:
                self._push_notifications([emit_ev])

    def _flush_pending_cash_recovery(self) -> None:
        """R2 P2-C / R3 P3-2: Emit any recovery notification previously deferred by the 60s throttle once elapsed."""
        now_m = time.monotonic()
        emit_ev: Optional[dict[str, Any]] = None
        with self._bal_cache_lock:
            ev = self._pending_cash_recovery_event
            if ev is None:
                return
            if self._cash_block_active:
                self._pending_cash_recovery_event = None
                return
            if (now_m - self._last_cash_recovery_alert_mono) < 60.0:
                return
            self._pending_cash_recovery_event = None
            self._last_cash_recovery_alert_mono = now_m
            self._last_cash_block_alert_mono.clear()
            self._cash_block_alert_notified = False
            emit_ev = ev
        if emit_ev is not None:
            self._emit("buy_cash_recovered", emit_ev)
            self._push_notifications([emit_ev])

    def _emit_buy_cash_blocked_throttled(
        self,
        symbol: str,
        reason: str,
        block_code: str,
        required_net_usd: float = 0.0,
    ) -> dict[str, Any]:
        req_amt = round(max(float(required_net_usd or 0.0), 0.0), 2)
        sym_key = (symbol or "ALL").upper().strip() or "ALL"
        now_m = time.monotonic()
        ev = {
            "event": "buy_blocked_insufficient_cash",
            "symbol": symbol,
            "block_code": block_code,
            "reason": reason,
        }
        should_notify = False
        with self._bal_cache_lock:
            if block_code == "insufficient_cash":
                self._insufficient_buy_requirements[sym_key] = (req_amt, block_code, now_m, reason)
            else:
                self._blocked_buy_requirements[sym_key] = (req_amt, block_code, now_m)
                self._cash_block_active = True
                self._last_cash_block_reason = reason
            # New block cancels any deferred recovery notice
            self._pending_cash_recovery_event = None
            key = f"{sym_key}:{block_code}"
            last_m = self._last_cash_block_alert_mono.get(key, 0.0)
            if (now_m - last_m) >= 600.0:
                self._last_cash_block_alert_mono[key] = now_m
                self._cash_block_alert_notified = True
                should_notify = True
        if should_notify:
            self._emit("buy_blocked_insufficient_cash", ev)
            self._push_notifications([ev])
            ev["_notified"] = True
        return ev

    def _maybe_emit_buy_cash_recovered(
        self, gate: dict[str, Any], *, symbol: str = ""
    ) -> None:
        """P2-2 / R2 P2-C / R3 P3-2: Clear expired entries, clear `symbol` unconditionally on any successful BUY for it,
        and ONLY emit recovery & clear block throttle when ALL active blocked requirements are satisfied!
        If recovery is temporarily throttled (60s), preserve block throttle and queue recovery for flush!
        """
        self._prune_expired_blocked_requirements()
        acct_ok = bool(gate.get("allowed")) or gate.get("block_code") == "insufficient_cash"
        if not acct_ok:
            self._flush_pending_cash_recovery()
            return
        eff_free = float(gate.get("effective_free_cash_usd") or 0.0)
        buf_pct = max(float(gate.get("buy_cash_buffer_pct") or 0.0), 0.0)
        sym_key = (symbol or "").upper().strip()
        now_m = time.monotonic()
        emit_ev: Optional[dict[str, Any]] = None
        should_flush = False
        with self._bal_cache_lock:
            if not self._has_cash_block_state():
                should_flush = True
            else:
                def settled(key: str, req_amt: float) -> bool:
                    # R2 P2-C: Any successful BUY for this symbol clears its blocked requirement (even if price dropped!)
                    return bool(sym_key and key == sym_key) or (
                        round(req_amt * (1.0 + buf_pct / 100.0), 2) <= eff_free + 1e-6
                    )

                # P1-F: The account-level lock is resolved. Orders still out of reach become per-order notices.
                cur, ccy_zh = self._cur(), "台幣" if self.currency == "TWD" else "美元"
                for k, (req_amt, _, ts_m) in self._blocked_buy_requirements.items():
                    if not settled(k, req_amt):
                        rsn = f"單筆買進金額超出目前可用{ccy_zh}（需 {cur}{req_amt:,.2f}，有效可用 {cur}{eff_free:,.2f}）"
                        self._insufficient_buy_requirements.setdefault(k, (req_amt, "insufficient_cash", ts_m, rsn))
                if gate.get("allowed"):
                    self._insufficient_buy_requirements = {
                        k: v for k, v in self._insufficient_buy_requirements.items() if not settled(k, v[0])
                    }
                self._blocked_buy_requirements = {}
                self._cash_block_active = False
                self._last_cash_block_reason = ""
                if not self._insufficient_buy_requirements:
                    ev = {
                        "event": "buy_cash_recovered",
                        "effective_free_cash_usd": eff_free,
                        "reason": (
                            f"{self._pool_zh()}有效可用台幣已恢復至 NT${eff_free:,.0f}，"
                            "防違約安全閘門已自動恢復買進運作。"
                            if self.currency == "TWD"
                            else (
                                f"{self._pool_zh()}有效可用美元已恢復至 {self._cur()}{eff_free:,.2f}，"
                                "防違約安全閘門已自動恢復買進運作。"
                            )
                        ),
                    }
                    if (now_m - self._last_cash_recovery_alert_mono) < 60.0:
                        # R2 P2-C: Keep block throttle intact while recovery is deferred; flush once 60s passes!
                        self._pending_cash_recovery_event = ev
                    else:
                        self._pending_cash_recovery_event = None
                        self._last_cash_recovery_alert_mono = now_m
                        self._last_cash_block_alert_mono.clear()
                        self._cash_block_alert_notified = False
                        emit_ev = ev
        if should_flush:
            self._flush_pending_cash_recovery()
            return
        if emit_ev is not None:
            self._emit("buy_cash_recovered", emit_ev)
            self._push_notifications([emit_ev])

    def _check_cash_block_recovery_after_pool_change(self) -> None:
        """P3-4 / R2 P2-C / R3 P3-2: Re-evaluate active block banner after pool/sync/reconcile changes."""
        self._prune_expired_blocked_requirements()
        with self._bal_cache_lock:
            is_active = self._has_cash_block_state()
            max_req = max(
                (v[0] for m in (self._blocked_buy_requirements, self._insufficient_buy_requirements) for v in m.values()),
                default=0.0,
            )
        if not is_active:
            self._flush_pending_cash_recovery()
            return
        rec_gate = self._evaluate_buy_cash_gate(
            max_req,
            force_refresh_broker=False,
            notify_on_block=False,
            read_only=True,
        )
        if rec_gate.get("allowed") or rec_gate.get("block_code") == "insufficient_cash":
            self._maybe_emit_buy_cash_recovered(rec_gate)

    def _calc_max_buyable_shares(
        self,
        unit_price: float,
        eff_free_cash: float,
        buf_pct: float = 0.0,
        other_open_buy_gross: float = 0.0,
        symbol: str = "",
        tif: str = "ROD",
        us_book: Optional[UsBuyBook] = None,
    ) -> int:
        """P3-2: Exact whole-share max buyable count via binary search over `_calc_fees()`
        so SinoPac $50k overflow fee tier + minimum fee + `buy_cash_buffer_pct` (and TW lot fees) are 100% exact!
        """
        if unit_price <= 0 or eff_free_cash <= 0:
            return 0
        buf_mult = 1.0 + max(float(buf_pct or 0.0), 0.0) / 100.0
        step = etf_execution.quantity_step(self.market, tif)
        hi = int(decimal_amount(eff_free_cash) // decimal_amount(max(unit_price, 0.01))) // step
        if hi <= 0:
            return 0
        lo = 0
        while lo < hi:
            mid = (lo + hi + 1) // 2
            f_mid = self._calc_fees(
                "BUY", mid * step, unit_price, extra_monthly_vol_usd=other_open_buy_gross, symbol=symbol, tif=tif
            )
            required = f_mid.buy_cash_reserve_net
            if us_book:
                required = max(required, us_book.incremental(f_mid.gross_order_value_usd))
            eff_req = round(required * buf_mult, 2)
            if eff_req <= eff_free_cash + 1e-6:
                lo = mid
            else:
                hi = mid - 1
        return lo * step

    def _compute_live_balance_bounds(
        self,
        b_obj: BrokerAccountBalance,
        *,
        local_free: float,
        local_expected_total: float,
        skimmed_cash: float,
        all_res: float,
        unconf_res: float,
        recent_buy_fills: float,
        recent_sell_fills: float,
        exclude_order_id: Optional[str] = None,
        tw_payable: Optional[tw_settlement.TwCombinedPayable] = None,
    ) -> tuple[float, Optional[float], float, float, float, float, float]:
        """Shared conservative buying-power & mismatch-diff calculation (R3 P3-1) used by BOTH
        `_evaluate_buy_cash_gate()` and `get_dashboard_snapshot()` so UI and hard gate ALWAYS agree!
        Returns `(b_avail, b_earmark, eff_f, eff_b_tot, c_diff, b_net_pend, effective_payable)`.
        """
        raw_avail = float(b_obj.available_cash_usd)
        b_avail = round(max(raw_avail, 0.0), 2)
        confirmed_res = max(all_res - unconf_res, 0.0)
        b_net_pend = round(float(b_obj.pending_settlement_usd or 0.0), 2)
        b_payable = round(
            max(
                float(b_obj.pending_payable_usd or 0.0),
                max(-b_net_pend, 0.0),
            ),
            2,
        )
        b_receivable = round(
            max(
                float(b_obj.pending_receivable_usd or 0.0),
                max(b_net_pend, 0.0),
            ),
            2,
        )
        unposted_sell_credit = max(recent_sell_fills - b_receivable, 0.0)
        b_earmark: Optional[float] = None

        if self.market == "TW" and not self._uses_simulated_cash():
            tw = tw_payable or tw_settlement.combined_payable(self.db, b_obj, self._now_utc())
            effective_payable = tw.statutory
            # Keep confirmed broker earmarks and local cash intact. Only bank bounds include both fees.
            if all_res > 0 and effective_payable > 0:
                with self._bal_cache_lock:
                    post_snap = {oid for oid, meta in self._post_bal_snap_buy_orders.items()
                                 if not meta.get("closed_pending_drop")}
                overlap, unconfirmed = tw_settlement.open_buy_filled_fee_overlap(self, post_snap, exclude_order_id)
                all_res = max(0, cents(all_res, -overlap))
                unconf_res = max(0, cents(unconf_res, -unconfirmed))
            raw_tot = b_obj.total_cash_usd
            if raw_tot is not None:
                b_earmark = cents(max(raw_tot - raw_avail, 0))
                hold = max(b_earmark - confirmed_res, 0)
                tot_bound = max(cents(raw_tot, -skimmed_cash, -effective_payable, -all_res), 0)
            else:
                raw_tot = cents(raw_avail, confirmed_res)
                hold, tot_bound = 0, local_free
            avail_bound = max(cents(raw_avail, -skimmed_cash, -unconf_res, -max(effective_payable - hold, 0)), 0)
            eff_f = min(local_free, avail_bound, tot_bound)
            if tw.has_reconcile_net:
                eff_b_for_mismatch = eff_b_tot = cents(raw_tot, tw.net_for_reconcile)
            else:
                eff_b_tot = cents(raw_tot, b_receivable, -tw.statutory)
                eff_b_for_mismatch = cents(raw_tot, b_receivable, tw.unposted_sell_only, -tw.recorded)
        elif b_obj.total_cash_usd is not None:
            raw_tot = float(b_obj.total_cash_usd)
            b_earmark = round(max(raw_tot - raw_avail, 0.0), 2)
            eff_b_tot = round(raw_tot + b_net_pend, 2)
            # R2 P1-A / R3 P1-1 / P2-1: Detect unsettled BUY fills whose debit has not yet appeared in
            # broker total OR payables (using exact NYSE T+1 dates so settled sales NEVER add false credit!).
            adjusted_excess = max((eff_b_tot + unposted_sell_credit) - local_expected_total, 0.0)
            local_unposted_payable = round(
                min(max(recent_buy_fills - b_payable, 0.0), adjusted_excess), 2
            )
            effective_payable = round(b_payable + local_unposted_payable, 2)
            unexplained_broker_hold = max((raw_tot - raw_avail) - confirmed_res, 0.0)
            unposted_for_avail = round(max(local_unposted_payable - unexplained_broker_hold, 0.0), 2)
            b_avail_bound = round(max(raw_avail - skimmed_cash - unconf_res - unposted_for_avail, 0.0), 2)
            b_tot_settled = round(raw_tot - skimmed_cash - effective_payable, 2)
            b_tot_bound = round(max(b_tot_settled - all_res, 0.0), 2)
            eff_f = min(local_free, b_avail_bound, b_tot_bound)
            eff_b_for_mismatch = round(eff_b_tot + unposted_sell_credit - local_unposted_payable, 2)
        else:
            # R2 P2-A (avail-only): Avoid double-deducting payables already reflected in `available_cash_usd`,
            # while still deducting unapplied broker OR local T+1 BUY payables!
            avail_excess = max(
                (raw_avail + confirmed_res + b_receivable + unposted_sell_credit) - local_expected_total,
                0.0,
            )
            unapplied_payable = round(min(max(b_payable, recent_buy_fills), avail_excess), 2)
            effective_payable = max(b_payable, unapplied_payable)
            b_avail_bound = round(max(raw_avail - skimmed_cash - unconf_res - unapplied_payable, 0.0), 2)
            eff_f = min(local_free, b_avail_bound)
            eff_b_tot = round((raw_avail + confirmed_res) + b_receivable - unapplied_payable, 2)
            eff_b_for_mismatch = round(eff_b_tot + unposted_sell_credit, 2)

        c_diff = round(eff_b_for_mismatch - local_expected_total, 2)
        if c_diff < 0.0:
            eff_f = min(eff_f, round(max(local_free + c_diff, 0.0), 2))
        return b_avail, b_earmark, eff_f, eff_b_tot, c_diff, b_net_pend, effective_payable

    def _get_active_bots_waiting_reserve(self, settings: Optional[AppSettings] = None) -> float:
        """Untriggered buy reserve of active (non-paused, non-buy_paused, non-exiting) bots."""
        s = settings or self.db.get_settings()
        bots = self.db.list_bots()
        open_orders = self.db.list_reserved_orders()
        _resumable_halts = {"帳號急停", "機器人暫停", "已停止加碼", "停利賣出中，不反向買進"}
        def _comp_amt(c: Any) -> float:
            cap = float(getattr(c, "budget_cap_usd", 0.0) or 0.0)
            if cap > 0:
                return cap
            trig = float(getattr(c, "original_trigger_price", 0.0) or 0.0)
            qty = int(getattr(c, "quantity", 0) or 0)
            if trig > 0 and qty > 0:
                return float(self._calc_fees("BUY", qty, trig, symbol=c.symbol).buy_cash_reserve_net)
            return 0.0
        comp_tranche_res: dict[tuple[str, int], float] = {}
        deferred_comp_res: dict[tuple[str, int], float] = {}
        for st in ("queued", "processing", "resting_limit"):
            for c in self.db.list_compensation_orders(status=st):
                if c.action != "BUY" or int(getattr(c, "quantity", 0) or 0) <= 0:
                    continue
                if c.source not in ("bot", "custom_etf") or not c.bot_id or c.leg_type != "tranche":
                    continue
                key = (str(c.bot_id), int(c.leg_index or 0))
                amt = _comp_amt(c)
                if c.status != "processing" and getattr(c, "cash_deferred", False):
                    deferred_comp_res[key] = round(deferred_comp_res.get(key, 0.0) + amt, 2)
                else:
                    comp_tranche_res[key] = round(comp_tranche_res.get(key, 0.0) + amt, 2)
        open_order_ids: set[str] = set()
        open_tranche_res: dict[tuple[str, int], float] = {}
        for o in open_orders:
            open_order_ids.add(str(o.id))
            if getattr(o, "broker_order_id", None):
                open_order_ids.add(str(o.broker_order_id))
            if o.action != "BUY" or not o.bot_id or o.leg_type != "tranche":
                continue
            rem = max(int(o.quantity) - int(o.filled_quantity or 0), 0)
            if rem <= 0:
                continue
            unit = float(o.limit_price or 0.0)
            if unit <= 0:
                continue
            net = (tw_settlement.remaining_buy_reserve(self, o, unit) if self.market == "TW"
                   else self._remaining_us_buy_reserve(o))
            key = (str(o.bot_id), int(o.leg_index or 0))
            open_tranche_res[key] = round(open_tranche_res.get(key, 0.0) + net, 2)
        reserve = 0.0
        for b in bots:
            if b.is_paused or b.buy_paused or b.status == "paused" or self._bot_exit_active(b):
                continue
            for tr in b.tranches:
                key = (b.id, int(tr.index))
                open_res = open_tranche_res.get(key, 0.0)
                comp_res = comp_tranche_res.get(key, 0.0)
                def_res = deferred_comp_res.get(key, 0.0)
                need = 0.0
                if b.custom_etf_id:
                    if tr.status not in ("waiting", "submitted"):
                        continue
                    if tr.status == "submitted":
                        legs = getattr(tr, "etf_legs", None) or []
                        has_active_leg = any(
                            int(getattr(lg, "filled_shares", 0) or 0) < int(getattr(lg, "planned_shares", 0) or 0)
                            and ((getattr(lg, "halt_reason", "") or "") == "" or getattr(lg, "halt_reason", "") in _resumable_halts)
                            for lg in legs
                        )
                        if not has_active_leg and def_res <= 0:
                            continue
                    already = round(
                        sum(float(getattr(lg, "filled_value_usd", 0.0) or 0.0) for lg in (getattr(tr, "etf_legs", None) or []))
                        + open_res + comp_res,
                        2,
                    )
                    need = max(round(max(float(tr.allocated_usd or 0.0) - already, 0.0), 2), def_res)
                elif tr.status == "waiting":
                    rem = max(int(tr.planned_shares or 0) - int(tr.filled_shares or 0), 0)
                    if rem <= 0 and def_res <= 0:
                        continue
                    res_net = (
                        float(self._calc_fees("BUY", rem, float(tr.trigger_price), symbol=b.symbol).buy_cash_reserve_net)
                        if rem > 0 and float(tr.trigger_price or 0.0) > 0
                        else 0.0
                    )
                    if int(tr.filled_shares or 0) > 0:
                        need = res_net
                    else:
                        alloc = float(tr.allocated_usd or 0.0)
                        need = max(alloc, res_net) if alloc > 0 else res_net
                    need = max(round(max(need - open_res - comp_res, 0.0), 2), def_res)
                elif tr.status == "submitted" and def_res > 0:
                    tracked_open = bool(getattr(tr, "staged_order_id", None) and str(tr.staged_order_id) in open_order_ids)
                    covered = (not tracked_open) and (int(tr.planned_shares or 0) - int(tr.filled_shares or 0) > 0)
                    if not covered:
                        need = def_res
                else:
                    continue
                if need > 0:
                    reserve = round(reserve + need, 2)
        return round(reserve, 2)

    def _evaluate_buy_cash_gate(
        self,
        required_net_usd: float,
        *,
        candidate_gross_usd: Optional[float] = None,
        exclude_order_id: Optional[str] = None,
        exclude_comp_id: Optional[str] = None,
        exclude_comp_ids: Optional[set[str]] = None,
        exclude_staged_bot_leg: Optional[tuple[str, int]] = None,
        force_refresh_broker: bool = False,
        respect_fail_cache: bool = True,
        symbol: str = "",
        notify_on_block: bool = False,
        read_only: bool = False,
        reserve_active_bots: bool = False,
    ) -> dict[str, Any]:
        """Conservative Anti-Default Buying Power Hard Gate:
        - Local bound = `pools.broker_cash_usd - all_reserved_usd`.
        - Shioaji simulation uses the local bound only (its balance API is not authoritative).
        - Real-money modes ALSO check live broker USD balance (`get_account_balance()`):
          * P0-2 / R2 P1-B: Fails closed when `settlement_verified=False` in strict mode.
          * P1-1 / R2 P1-A: Deducts ALL T+1 `pending_payable_usd` PLUS local unposted BUY fills
            from `order_fills` (never masked by unsettled sell receivables or delayed `settlements()`!).
          * P1-5: Subtracts `pools.skimmed_cash_pool_usd` from BOTH broker available & total bounds!
          * P2-5: Confirmed negative broker balance clamps to `$0.00` buying power in EVERY mode!
          * P2-7: Small gaps `< max(tol, $25, 0.1%)` conservatively deduct shortfall from effective free cash;
            material gaps trigger hard lock (`block_code="cash_mismatch"`) when `block_buy_on_cash_mismatch=True`.
        - Applies configurable `buy_cash_buffer_pct` safety cushion on `required_net_usd`.
        """
        settings = self.db.get_settings()
        pools = self.db.get_pools()
        req_net = round(max(float(required_net_usd), 0.0), 2)
        buf_pct = max(float(settings.buy_cash_buffer_pct or 0.0), 0.0)
        # C++ with_pct_2dp mirrors binary64 rounding here, including 98953 * 1.015 -> 100437.29.
        eff_required = round(req_net * (1.0 + buf_pct / 100.0), 2)
        skimmed_cash = round(max(float(pools.skimmed_cash_pool_usd or 0.0), 0.0), 2)

        ccy_sym = "NT$" if self.currency == "TWD" else "$"
        ccy_zh = "台幣" if self.currency == "TWD" else "美元"
        settle_lbl = "T+2" if self.market == "TW" else "T+1"
        bot_wait = 0.0
        bot_res = 0.0
        if reserve_active_bots and (settings.protect_active_bot_reserve or read_only):
            bot_wait = self._get_active_bots_waiting_reserve(settings)
            if settings.protect_active_bot_reserve:
                bot_res = bot_wait

        def reservations(read_only):
            nonlocal req_net, eff_required
            total, unconfirmed, _, book = self._buy_reservation_details(
                exclude_order_id=exclude_order_id, exclude_comp_id=exclude_comp_id,
                exclude_comp_ids=exclude_comp_ids, exclude_staged_bot_leg=exclude_staged_bot_leg,
                read_only=read_only,
            )
            if book and required_net_usd > 0:
                if candidate_gross_usd is not None:
                    req_net = max(required_net_usd, book.incremental(candidate_gross_usd))
                else:
                    # A budget-only request may also displace previously promotional volume.
                    req_net = cents(required_net_usd, book.displaced_fees(required_net_usd))
                eff_required = round(req_net * (1.0 + buf_pct / 100.0), 2)
            return total, unconfirmed

        if self._is_paper_broker():
            all_res, unconf_res = reservations(read_only)
            local_free = round(max(pools.broker_cash_usd - all_res - bot_res, 0.0), 2)
            allowed = local_free + 1e-6 >= eff_required
            reason = ""
            if not allowed:
                buf_txt = f"（含 {buf_pct:g}% 安全緩衝後需 {ccy_sym}{eff_required:,.2f}）" if buf_pct > 0 else ""
                bot_txt = f" 及運行中機器人預留 {ccy_sym}{bot_res:,.2f}" if bot_res > 0.01 else ""
                hint = "；若需動用請先暫停機器人或於設定關閉網格預備金保護" if bot_res > 0.01 else ""
                reason = (
                    f"{self._pool_zh()}自由可用{ccy_zh}不足（需 {ccy_sym}{req_net:,.2f}{buf_txt}，"
                    f"扣除圈存 {ccy_sym}{all_res:,.2f}{bot_txt} 後僅剩 {ccy_sym}{local_free:,.2f}{hint}）"
                )
                if notify_on_block:
                    self._emit_buy_cash_blocked_throttled(
                        symbol, reason, "insufficient_cash", required_net_usd=req_net
                    )
            return {
                "allowed": allowed,
                "block_code": "" if allowed else "insufficient_cash",
                "reason": reason,
                "required_net_usd": req_net,
                "effective_required_usd": eff_required,
                "buy_cash_buffer_pct": buf_pct,
                "local_free_cash_usd": local_free,
                "broker_available_cash_usd": None,
                "broker_earmark_usd": None,
                "effective_free_cash_usd": local_free,
                "active_bots_waiting_usd": bot_wait,
                "active_bots_reserve_usd": bot_res,
                "balance_source": "paper",
            }

        # Non-paper broker: fetch live/cached USD balance FIRST so `_seed_live_balance_cache()` peels off
        # broker-earmarked post-snapshot BUY orders BEFORE we compute `unconf_res`!
        need_force = bool(force_refresh_broker or (not read_only and self._has_active_cash_deficit_mismatch()))
        bal, bal_src = self._get_live_broker_balance_cached(
            force_refresh=need_force,
            read_only=read_only,
            respect_fail_cache=respect_fail_cache,
        )

        all_res, unconf_res = reservations(read_only)
        local_free = round(max(pools.broker_cash_usd - all_res, 0.0), 2)
        prot_local = round(max(local_free - bot_res, 0.0), 2)

        def _fail_unavailable(msg: str) -> dict[str, Any]:
            if notify_on_block:
                self._emit_buy_cash_blocked_throttled(
                    symbol, msg, "balance_unavailable", required_net_usd=req_net
                )
            return {
                "allowed": False,
                "block_code": "balance_unavailable",
                "reason": msg,
                "required_net_usd": req_net,
                "effective_required_usd": eff_required,
                "buy_cash_buffer_pct": buf_pct,
                "local_free_cash_usd": prot_local,
                "broker_available_cash_usd": None,
                "broker_earmark_usd": None,
                "effective_free_cash_usd": 0.0,
                "active_bots_waiting_usd": bot_wait,
                "active_bots_reserve_usd": bot_res,
                "balance_source": "unavailable",
            }

        if bal is None:
            if settings.strict_live_balance_check and self._broker_supports_live_balance_check():
                return _fail_unavailable(
                    f"防違約安全閘門：目前無法即時向券商 API 驗證{ccy_zh}可用餘額，"
                    "為防止違約交割已暫停買進（待餘額查詢恢復後自動解除，賣出與停利不受影響）"
                )
            if self.market == "TW" and not settings.strict_live_balance_check:
                # remaining_buy_reserve already includes the statutory gap on partial live buys.
                covered = {o.id for o in self.db.list_reserved_orders()
                           if o.action == "BUY" and o.filled_quantity < o.quantity
                           and exclude_order_id not in (o.id, o.broker_order_id)}
                try:
                    gaps, absorbed = self._tw_unsettled_fee_rebate_budget_by_date(
                        settings, now_utc=self._now_utc(), covered_buys=covered)
                    gap = cents(*(max(0, cents(v, -(absorbed or {}).get(d, 0))) for d, v in gaps.items()))
                except Exception:
                    return _fail_unavailable("台股未交割手續費暫時無法核對，已暫停買進。")
                prot_local = max(0, cents(prot_local, -gap))
            allowed = prot_local + 1e-6 >= eff_required
            reason = ""
            if not allowed:
                buf_txt = f"（含 {buf_pct:g}% 安全緩衝後需 {ccy_sym}{eff_required:,.2f}）" if buf_pct > 0 else ""
                bot_txt = f" 及運行中機器人預留 {ccy_sym}{bot_res:,.2f}" if bot_res > 0.01 else ""
                hint = "；若需動用請先暫停機器人或於設定關閉網格預備金保護" if bot_res > 0.01 else ""
                reason = (
                    f"{self._pool_zh()}自由可用{ccy_zh}不足（需 {ccy_sym}{req_net:,.2f}{buf_txt}，"
                    f"扣除圈存 {ccy_sym}{all_res:,.2f}{bot_txt} 後僅剩 {ccy_sym}{prot_local:,.2f}{hint}）"
                )
                if notify_on_block:
                    self._emit_buy_cash_blocked_throttled(
                        symbol, reason, "insufficient_cash", required_net_usd=req_net
                    )
            res = {
                "allowed": allowed,
                "block_code": "" if allowed else "insufficient_cash",
                "reason": reason,
                "required_net_usd": req_net,
                "effective_required_usd": eff_required,
                "buy_cash_buffer_pct": buf_pct,
                "local_free_cash_usd": prot_local,
                "broker_available_cash_usd": None,
                "broker_earmark_usd": None,
                "effective_free_cash_usd": prot_local,
                "active_bots_waiting_usd": bot_wait,
                "active_bots_reserve_usd": bot_res,
                "balance_source": "local_only",
            }
            if not allowed and not read_only:
                self._maybe_emit_buy_cash_recovered(res, symbol="")
            return res

        if (
            not bal.settlement_verified
            and settings.strict_live_balance_check
            and self._broker_supports_live_balance_check()
        ):
            return _fail_unavailable(
                f"防違約安全閘門：目前無法確認券商 {settle_lbl} 未交割應付款明細（settlements 異常或幣別／欄位不明），"
                "為防止違約交割已暫停買進（待查詢恢復後自動解除，賣出與停利不受影響）"
            )

        local_expected_total = round(pools.broker_cash_usd + skimmed_cash, 2)
        tol = max(float(settings.cash_reconcile_tolerance_usd or 1.0), 0.01)
        hard_lock_tol = max(tol, 25.0, round(local_expected_total * 0.001, 2))
        try:
            recent_buy_fills, recent_sell_fills = self._get_recent_unsettled_fill_cashflows_usd(
                buy_extra_business_days=0
            )
        except Exception as exc:
            logger.exception("Failed reading recent order_fills in anti-default buy cash gate: %s", exc)
            return _fail_unavailable(
                f"防違約安全閘門：無法讀取近期成交明細以驗證 {settle_lbl} 應付款，"
                "為防止違約交割已暫停買進（待資料庫恢復後自動解除，賣出與停利不受影響）"
            )

        def _compute_bounds(
            b_obj: BrokerAccountBalance,
        ) -> tuple[float, Optional[float], float, float, float, float, float]:
            return self._compute_live_balance_bounds(
                b_obj,
                local_free=local_free,
                local_expected_total=local_expected_total,
                skimmed_cash=skimmed_cash,
                all_res=all_res,
                unconf_res=unconf_res,
                recent_buy_fills=recent_buy_fills,
                recent_sell_fills=recent_sell_fills,
                exclude_order_id=exclude_order_id,
            )

        broker_avail, broker_earmark, eff_free, eff_broker_total, cash_diff, pend_settle, pend_payable = _compute_bounds(bal)
        deficit_blocked = settings.block_buy_on_cash_mismatch and (cash_diff < -hard_lock_tol)
        prot_eff = round(max(eff_free - bot_res, 0.0), 2)

        # Self-recovery: if cached balance appears short or mismatched while local ledger thinks we have funds,
        # refresh ONCE directly from broker API so a brand-new deposit or T+1 settlement unlocks buying immediately!
        if (
            not read_only
            and bal_src == "cached"
            and (deficit_blocked or (prot_eff + 1e-6 < eff_required <= prot_local + 1e-6))
        ):
            fresh_bal, fresh_src = self._get_live_broker_balance_cached(
                force_refresh=True,
                read_only=False,
                respect_fail_cache=respect_fail_cache,
            )
            if fresh_bal is None:
                if (
                    settings.strict_live_balance_check
                    and self._broker_supports_live_balance_check()
                ):
                    return _fail_unavailable(
                        f"防違約安全閘門：即時重查券商{ccy_zh}餘額失敗，"
                        "為防止違約交割已暫停買進（待餘額查詢恢復後自動解除，賣出與停利不受影響）"
                    )
            else:
                if (
                    not fresh_bal.settlement_verified
                    and settings.strict_live_balance_check
                    and self._broker_supports_live_balance_check()
                ):
                    return _fail_unavailable(
                        f"防違約安全閘門：即時重查券商 {settle_lbl} 未交割應付款明細失敗，"
                        "為防止違約交割已暫停買進（待查詢恢復後自動解除，賣出與停利不受影響）"
                    )
                bal, bal_src = fresh_bal, fresh_src
                all_res, unconf_res = reservations(False)
                local_free = round(max(pools.broker_cash_usd - all_res, 0.0), 2)
                prot_local = round(max(local_free - bot_res, 0.0), 2)
                broker_avail, broker_earmark, eff_free, eff_broker_total, cash_diff, pend_settle, pend_payable = _compute_bounds(bal)
                deficit_blocked = settings.block_buy_on_cash_mismatch and (
                    cash_diff < -hard_lock_tol
                )
                prot_eff = round(max(eff_free - bot_res, 0.0), 2)

        if deficit_blocked:
            reason = (
                f"防違約安全閘門：券商實盤{ccy_zh}（{ccy_sym}{eff_broker_total:,.2f}，可用 {ccy_sym}{broker_avail:,.2f}）"
                f"低於本機帳本（{ccy_sym}{local_expected_total:,.2f}，短少 {cash_diff:+,.2f}），"
                "已暫停買進以防違約交割（待補足資金或對帳一致後自動恢復）"
            )
            if notify_on_block:
                self._emit_buy_cash_blocked_throttled(
                    symbol, reason, "cash_mismatch", required_net_usd=req_net
                )
            return {
                "allowed": False,
                "block_code": "cash_mismatch",
                "reason": reason,
                "required_net_usd": req_net,
                "effective_required_usd": eff_required,
                "buy_cash_buffer_pct": buf_pct,
                "local_free_cash_usd": prot_local,
                "broker_available_cash_usd": broker_avail,
                "broker_earmark_usd": broker_earmark,
                "effective_free_cash_usd": prot_eff,
                "active_bots_waiting_usd": bot_wait,
                "active_bots_reserve_usd": bot_res,
                "balance_source": bal_src,
            }

        allowed = prot_eff + 1e-6 >= eff_required
        reason = ""
        if not allowed:
            buf_txt = f"（含 {buf_pct:g}% 安全緩衝後需 {ccy_sym}{eff_required:,.2f}）" if buf_pct > 0 else ""
            settle_parts: list[str] = []
            if pend_payable > 0.01:
                settle_parts.append(f"未交割應付 -{ccy_sym}{pend_payable:,.2f}")
            elif abs(pend_settle) > 0.01:
                settle_parts.append(f"未交割款 {ccy_sym}{pend_settle:+,.2f}")
            if skimmed_cash > 0.01:
                settle_parts.append(f"抽水保留 {ccy_sym}{skimmed_cash:,.2f}")
            if bot_res > 0.01:
                settle_parts.append(f"運行中機器人預留 {ccy_sym}{bot_res:,.2f}")
            extra_txt = f"，{'／'.join(settle_parts)}" if settle_parts else ""
            bot_hint = "；若需動用請先暫停機器人或於設定關閉網格預備金保護" if bot_res > 0.01 else ""
            reason = (
                f"防違約安全閘門攔截買進：自由{ccy_zh}不足（需 {ccy_sym}{req_net:,.2f}{buf_txt}，"
                f"有效可用{ccy_zh}僅 {ccy_sym}{prot_eff:,.2f}；本機扣除圈存 {ccy_sym}{prot_local:,.2f}／券商即時可用 {ccy_sym}{broker_avail:,.2f}{extra_txt}{bot_hint}）"
            )
            if notify_on_block:
                self._emit_buy_cash_blocked_throttled(
                    symbol, reason, "insufficient_cash", required_net_usd=req_net
                )
        res = {
            "allowed": allowed,
            "block_code": "" if allowed else "insufficient_cash",
            "reason": reason,
            "required_net_usd": req_net,
            "effective_required_usd": eff_required,
            "buy_cash_buffer_pct": buf_pct,
            "local_free_cash_usd": prot_local,
            "broker_available_cash_usd": broker_avail,
            "broker_earmark_usd": broker_earmark,
            "effective_free_cash_usd": prot_eff,
            "active_bots_waiting_usd": bot_wait,
            "active_bots_reserve_usd": bot_res,
            "balance_source": bal_src,
        }
        if not allowed and not read_only:
            self._maybe_emit_buy_cash_recovered(res, symbol="")
        return res

    def _get_reserved_bot_sell_shares(
        self,
        bot_id: str,
        exclude_order_id: Optional[str] = None,
        exclude_comp_id: Optional[str] = None,
    ) -> int:
        """P0-5: Count ALL in-flight SELL shares for a bot (open/cancel_pending/unknown/needs_review orders, STG tiers, active comps)."""
        today, future = self._bot_sell_reservations(bot_id, exclude_order_id, exclude_comp_id)
        return today + future

    def _bot_sell_reservations(self, bot_id, exclude_order_id=None, exclude_comp_id=None):
        reserved = future = 0
        tracked_ids: set[str] = set()
        tiers_with_orders: set[int] = set()
        for o in self.db.list_reserved_orders():
            if o.broker_order_id:
                tracked_ids.add(o.broker_order_id)
            tracked_ids.add(o.id)
            if o.bot_id == bot_id and o.action == "SELL" and o.leg_type == "tp_tier":
                tiers_with_orders.add(int(o.leg_index))
            if o.id == exclude_order_id:
                continue
            if o.bot_id == bot_id and o.action == "SELL":
                reserved += max(o.quantity - o.filled_quantity, 0)
        bot = self.db.get_bot(bot_id)
        if bot:
            for t in bot.tp_tiers:
                if t.status in ("staged", "submitted", "cancel_pending", "unknown"):
                    if t.staged_order_id and t.staged_order_id in tracked_ids:
                        continue
                    if t.tier in tiers_with_orders:
                        continue  # red-team P2-5: its live whole/odd leg is already counted above (never twice)
                    reserved += max(t.planned_shares - t.filled_shares, 0)
        for comp in (
            self.db.list_compensation_orders(status="queued")
            + self.db.list_compensation_orders(status="resting_limit")
            + self.db.list_compensation_orders(status="processing")
        ):
            if exclude_comp_id and comp.id == exclude_comp_id:
                continue
            if comp.source == "bot" and comp.bot_id == bot_id and comp.action == "SELL":
                if (self.market == "TW" and comp.status == "queued" and comp.target_et_date
                        and comp.target_et_date[:10] > self._tw_today()):
                    future += max(comp.quantity, 0)
                else:
                    reserved += max(comp.quantity, 0)
        return reserved, future

    def _get_free_bot_sell_shares(
        self,
        bot: BotConfig,
        exclude_order_id: Optional[str] = None,
        exclude_comp_id: Optional[str] = None,
        *,
        t1: bool = True,
    ) -> int:
        """Shares this bot may sell RIGHT NOW: holdings - in-flight sells, and (TW, Wave 2 A3) minus shares bought
        today (T+0 lock), cross-checked against the broker's `yd_quantity` (the more conservative value wins)."""
        locked = self._t0_locked(bot_id=bot.id) if (t1 and self.market == "TW") else 0
        today, future = self._bot_sell_reservations(bot.id, exclude_order_id, exclude_comp_id)
        free = max(0, bot.total_shares - today - max(future, locked))
        return self._t1_cap(free, bot.symbol) if (t1 and self.market == "TW") else free

    def _get_reserved_manual_sell_shares(
        self, symbol: str, exclude_comp_id: Optional[str] = None
    ) -> int:
        today, future = self._manual_sell_reservations(symbol, exclude_comp_id)
        return today + future

    def _manual_sell_reservations(self, symbol, exclude_comp_id=None):
        sym = symbol.upper().strip()
        reserved = future = 0
        for o in self.db.list_reserved_orders():
            if o.symbol == sym and o.action == "SELL" and (o.leg_type == "spot" or not o.bot_id):
                reserved += max(o.quantity - o.filled_quantity, 0)
        for comp in (
            self.db.list_compensation_orders(status="queued")
            + self.db.list_compensation_orders(status="resting_limit")
            + self.db.list_compensation_orders(status="processing")
        ):
            if exclude_comp_id and comp.id == exclude_comp_id:
                continue
            if comp.source == "spot" and comp.symbol == sym and comp.action == "SELL":
                if (self.market == "TW" and comp.status == "queued" and comp.target_et_date
                        and comp.target_et_date[:10] > self._tw_today()):
                    future += max(comp.quantity, 0)
                else:
                    reserved += max(comp.quantity, 0)
        return reserved, future

    def _set_bot_leg_status(
        self, order: OrderRecord, leg_status: str, staged_order_id: Optional[str] = None
    ) -> None:
        """P1-3: NEVER allow an old-cycle order or non-owning order to overwrite a new-cycle bot leg!"""
        if not order.bot_id:
            return
        bot = self.db.get_bot(order.bot_id)
        if not bot:
            return
        if order.cycle_count is not None and order.cycle_count != bot.cycle_count:
            return
        if bot.custom_etf_id:
            self._refresh_etf_basket_status(bot)
            self.db.save_bot(bot)
            return
        order_refs = {ref for ref in (order.id, order.broker_order_id) if ref}
        changed = False
        if order.leg_type == "tranche":
            for tr in bot.tranches:
                if tr.index == order.leg_index and tr.status != "filled":
                    if tr.staged_order_id and order_refs and tr.staged_order_id not in order_refs:
                        continue
                    tr.status = leg_status  # type: ignore[assignment]
                    if staged_order_id is not None:
                        tr.staged_order_id = staged_order_id or None
                    changed = True
        elif order.leg_type == "tp_tier":
            for t in bot.tp_tiers:
                if t.tier == order.leg_index and t.status != "filled":
                    if t.staged_order_id and order_refs and t.staged_order_id not in order_refs:
                        continue
                    if t.tier == 3 and t.exit_active and leg_status != "unknown":
                        continue  # Wave 2 (A2): a cancel in flight never ends the `exiting` state
                    t.status = leg_status  # type: ignore[assignment]
                    if staged_order_id is not None:
                        t.staged_order_id = staged_order_id or None
                    changed = True
        if changed:
            self.db.save_bot(bot)

    @staticmethod
    def _compute_cancel_retry_iso(attempts: int) -> str:
        """P1-4: Exponential backoff (15s -> 30s -> 60s -> 120s -> 240s -> 300s cap), never permanently gives up."""
        delay_sec = min(15 * (2 ** min(max(attempts - 1, 0), 5)), 300)
        return (datetime.now(timezone.utc) + timedelta(seconds=delay_sec)).isoformat()

    def _maybe_emit_cancel_failed_alert(
        self, rec: OrderRecord, fallback_msg: str
    ) -> Optional[dict[str, Any]]:
        """P1-4: Emit cancel_failed_alert on >=3 attempts (or immediately on Tier 3) and repeat periodically every 180s."""
        is_tier3 = rec.leg_type == "tp_tier" and rec.leg_index == 3
        if not is_tier3 and rec.cancel_attempts < 3:
            return None
        now_dt = datetime.now(timezone.utc)
        should_alert = True
        if rec.last_cancel_alert_at:
            try:
                prev_dt = datetime.fromisoformat(rec.last_cancel_alert_at)
                if prev_dt.tzinfo is None:
                    prev_dt = prev_dt.replace(tzinfo=timezone.utc)
                should_alert = (now_dt - prev_dt).total_seconds() >= 180.0
            except Exception:
                should_alert = True
        if not should_alert:
            return None
        rec.last_cancel_alert_at = now_dt.isoformat()
        self.db.save_order(rec)
        ev_cf = {
            "event": "cancel_failed_alert",
            "order": rec.model_dump(),
            "reason": rec.last_cancel_error or fallback_msg or "撤單請求失敗",
        }
        self._emit("cancel_failed_alert", ev_cf)
        self._push_notifications([ev_cf])
        return ev_cf

    def _owns_broker_account(self, update, order=None):
        if isinstance(self.broker, (ShioajiTWBroker, ShioajiUSBroker)):
            if not self.broker.owns_trade_account(update.account_identity):
                return False
        elif self.db.active_mode in LIVE_ACCOUNT_IDS:
            identity = self._session_order_identity()
            if not identity or identity != update.account_identity:
                return False
        return order is None or evidence.account_matches(self.db, order.id, update.account_identity)

    def _cancel_owned(self, order, update, *, force_through_price_conflict=False) -> bool:
        day = self._order_et_date(order)
        price_lock = self.db.get_kv("price_conflict:" + order.id)
        waive_price = force_through_price_conflict and price_lock == "corroboration"
        require_day = (
            waive_price or isinstance(self.broker, (ShioajiTWBroker, ShioajiUSBroker))
            or getattr(update, "sdk_report", False)
            or bool(getattr(update, "trade_date_ymd", ""))
        )
        if (not update or not self._owns_broker_account(update, order)
                or not evidence.owns(order, update, require_day=require_day, fallback_day=day)
                or not evidence.matching_deal_session(order, update, day)
                or order.manual_fill_reversed or order.last_fractional_qty is not None
                or order.pricing_requires_deals
                or update.filled_qty < evidence.quantity_floor(self.db, order)
                or update.filled_qty >= order.quantity):
            return False
        if waive_price:
            # Only the price is in doubt. Neither a terminal report nor damaged
            # executions establish that there is still an order to cancel.
            proven_open = evidence.working(update) or (update.price_conflict and (
                (update.status == "unknown" and update.price_conflict_working)
                or (update.status in ("submitted", "partially_filled") and not update.unproven_working)))
            if (not proven_open or not update.filled_qty or update.unverified_cancel
                    or update.cancel_evidence_conflict or update.deal_conflict or update.deal_data_anomaly
                    or update.has_fractional_fill or update.exact_filled_qty not in (None, update.filled_qty)
                    or evidence.incomplete_deals(update)
                    or (update.deals and sum(d.quantity for d in update.deals) != update.filled_qty)
                    or self.db.get_kv("identity_conflict:" + order.id)
                    or self.db.get_kv("unverified_cancel:" + order.id)):
                return False
        elif (not evidence.working(update) or price_lock or order.tentative_fill_price
              or update.filled_qty != order.filled_quantity
              or (update.filled_qty and (update.price_is_tentative or update.avg_fill_price != order.fill_price
                                         or update.avg_price_is_fallback or update.unpriced_deals_present))):
            return False
        return sum(self._order_et_date(row) in ("", day)
                   for row in self.db.list_orders_by_broker_id(order.broker_order_id)) == 1

    def _dispatch_cancel(self, order, observation=None, *, force_through_price_conflict=False):
        oid = order.broker_order_id
        if self._is_paper_broker():
            return self.broker.cancel_order(oid)
        verified = False

        def verify(update):
            nonlocal verified
            verified = self.db.get_order_by_id(order.id) == order and self._cancel_owned(
                order, update, force_through_price_conflict=force_through_price_conflict)
            return verified

        if isinstance(self.broker, (ShioajiTWBroker, ShioajiUSBroker)):
            identity = self.broker.order_account_identity()
            if not identity or not evidence.account_matches(self.db, order.id, identity):
                return False, "撤單帳戶與原委託不符，已停止撤單並保留圈存。"
            result = self.broker.cancel_order(oid, verify=verify)
            if verified:
                return result
        else:
            if observation is None:
                observation = self.broker.sync_open_orders([oid]).get(oid) or self.broker.get_order_status(oid)
            if verify(observation):
                return self.broker.cancel_order(oid)
        reason = "撤單前無法確認交易日、委託歸屬或成交股數，保留圈存待核對。"
        if self.db.get_order_by_id(order.id) == order and not self.db.get_kv("price_conflict:" + order.id):
            with self.db.atomic():
                self.db.set_kv("identity_conflict:" + order.id, utc_now_iso())
                self._quarantine_fill(order, reason)
        return False, reason

    def _request_cancel_order(
        self, order: OrderRecord, reason: str, *, force_through_price_conflict: bool = False
    ) -> tuple[bool, bool, bool, list[dict[str, Any]]]:
        """P0-3 / P1-4 / P1-7 Broker-Confirmed Cancel:
        Transitions order & leg to `cancel_pending` (keeping funds/shares locked!) and ONLY marks
        terminal `cancelled` once the broker explicitly confirms `status == 'cancelled'`.
        Schedules exponential-backoff retry (next_cancel_retry_at) so sync never double-tries in the same tick!
        Returns (confirmed_cancelled, still_pending, cancel_failed, sync_events).
        """
        sync_events: list[dict[str, Any]] = []
        # 1) Sync first so any already-filled shares settle cleanly
        sync_events.extend(self.sync_broker_orders(run_background=False))
        rec = self.db.get_order_by_id(order.id)
        if not rec:
            return False, False, False, sync_events
        if rec.status in ("cancelled", "expired"):
            return True, False, False, sync_events
        if rec.status in ("filled", "rejected"):
            return False, False, False, sync_events
        if not rec.broker_order_id:
            # Unknown / pending_submit without broker ID cannot be cancelled directly
            return False, True, False, sync_events
        # Wave 1 (3): after the close a DAY/ROD order is already dead -> verify & close locally, no cancel spam
        price_lock = self.db.get_kv("price_conflict:" + rec.id)
        if price_lock and not (force_through_price_conflict and price_lock == "corroboration"):
            return False, False, True, sync_events
        closed_res = self._closeout_on_cancel_request(rec)
        if closed_res is not None:
            c_conf, c_pend, c_fail, c_evs = closed_res
            return c_conf, c_pend, c_fail, sync_events + c_evs

        # 2) Mark cancel_pending atomically BEFORE calling broker.cancel_order
        with self.db.atomic():
            if price_lock:
                rec.user_cancel_requested = True
                rec.status = "needs_review"
            else:
                rec.status = "cancel_pending"
            rec.cancel_attempts = int(rec.cancel_attempts or 0) + 1
            rec.next_cancel_retry_at = self._compute_cancel_retry_iso(rec.cancel_attempts)
            rec.updated_at = utc_now_iso()
            rec.note = f"{rec.note} | 請求撤單：{reason}" if rec.note else f"請求撤單：{reason}"
            self.db.save_order(rec)
            self._set_bot_leg_status(rec, "unknown" if price_lock else "cancel_pending")

        # 3) Send cancel request to broker
        ok, cancel_msg = self._dispatch_cancel(rec, force_through_price_conflict=force_through_price_conflict)
        if self.db.get_order_by_id(rec.id) != rec:
            return False, True, not ok, sync_events
        if not ok:
            logger.warning("Broker cancel_order returned False for %s: %s", rec.broker_order_id, cancel_msg)
            rec.last_cancel_error = str(cancel_msg or "券商拒絕撤單請求")[:200]
            rec.next_cancel_retry_at = self._compute_cancel_retry_iso(rec.cancel_attempts)
            rec.updated_at = utc_now_iso()
            self.db.save_order(rec)
        else:
            rec.last_cancel_error = None
            rec.next_cancel_retry_at = (datetime.now(timezone.utc) + timedelta(seconds=30)).isoformat()
            self.db.save_order(rec)

        # 4) Re-sync immediately to see whether exchange already confirmed Cancelled or Filled!
        # (Because next_cancel_retry_at is in the future, sync_broker_orders will NOT double-retry in this tick!)
        sync_events.extend(self.sync_broker_orders(run_background=False))
        rec_after = self.db.get_order_by_id(rec.id)
        if not rec_after:
            return False, False, False, sync_events
        if rec_after.status == "cancelled":
            return True, False, False, sync_events
        if rec_after.status == "filled":
            return False, False, False, sync_events

        if not ok:
            ev_cf = self._maybe_emit_cancel_failed_alert(rec_after, cancel_msg)
            if ev_cf:
                sync_events.append(ev_cf)
            # Stay locked in cancel_pending for background retry, AND accurately flag cancel_failed=True!
            return False, False, True, sync_events

        # Still open / cancel_pending at exchange -> stay locked in cancel_pending until confirmed!
        return False, True, False, sync_events

    def cancel_order_by_id(self, order_id: str, reason: str = "使用者手動撤單") -> dict[str, Any]:
        """P1-1 / P1-7: Cancel (or retry cancelling) an open or `cancel_pending` broker order."""
        with self._mutation_lock("cancel_order_by_id"):
            order = self.db.review_target(order_id)
            # Audit P1-2: a cancelled `best_open` order awaiting its replacement is STILL stoppable by user cancel!
            if order.status == "cancelled" and order.mkt_reprice_requested and not order.mkt_reprice_done:
                order.user_cancel_requested = True
                order.mkt_reprice_requested = False
                order.mkt_reprice_done = True
                order.updated_at = utc_now_iso()
                self.db.save_order(order)
                self._emit(
                    "order_cancel_requested",
                    {
                        "order": order.model_dump(),
                        "confirmed": True,
                        "pending": False,
                        "failed": False,
                    },
                )
                return {
                    "ok": True,
                    "status": order.status,
                    "order": order.model_dump(),
                    "cancelled_confirmed": True,
                    "cancel_pending": False,
                    "cancel_failed": False,
                    "events": [],
                    "message": f"委託 {order.broker_order_id or order.id} 已停止自動追價改單",
                }
            if order.status in ("filled", "cancelled", "rejected", "expired"):
                raise ValueError(f"委託單已處於終態（{order.status}），無法撤單")
            # Red-team P1-11: a cancel from GridTrader ENDS the intent. Persist the mark BEFORE talking to the broker,
            # so neither a confirmed cancel nor an after-close expiry (close-out) can roll it to the next trading day.
            if not order.user_cancel_requested or order.mkt_reprice_requested:
                order.user_cancel_requested = True
                order.mkt_reprice_requested = False
                order.mkt_reprice_done = True
                order.updated_at = utc_now_iso()
                with self.db.atomic():
                    self.db.save_order(order)
                    self.db.delete_kv("deferred_t1_plan:" + order.id)
            hold_date = self._hold_bot_leg_after_user_cancel(
                order.bot_id, order.leg_type, order.leg_index, order.cycle_count, order.symbol
            )
            confirmed, pending, cancel_failed, sync_evs = self._request_cancel_order(
                order, reason, force_through_price_conflict=True)
            fresh = self.db.get_order_by_id(order.id) or order
            if sync_evs:
                self._push_notifications(sync_evs)
            self._emit(
                "order_cancel_requested",
                {
                    "order": fresh.model_dump(),
                    "confirmed": confirmed,
                    "pending": pending,
                    "failed": cancel_failed,
                },
            )
            return {
                "ok": not cancel_failed,
                "status": fresh.status,
                "order": fresh.model_dump(),
                "cancelled_confirmed": confirmed,
                "cancel_pending": pending,
                "cancel_failed": cancel_failed,
                "events": sync_evs,
                "message": (
                    f"委託 {fresh.broker_order_id or fresh.id} 已確認撤銷"
                    if confirmed
                    else (
                        f"撤單請求遭拒或失敗（{fresh.last_cancel_error or f'請稍後重試或至{self._broker_check_hint()}確認'}），維持圈存鎖定並將自動重試"
                        if cancel_failed
                        else (
                            f"已送出撤單請求（{fresh.broker_order_id or fresh.id}），等待券商確認撤銷（期間維持圈存鎖定）"
                            if pending
                            else f"委託已於撤單前狀態變更為 {fresh.status}"
                        )
                    )
                )
                + (
                    f"；機器人於 {hold_date} 交易日結束前不會自動重掛此批（暫停再恢復機器人可立即解除）"
                    if hold_date and fresh.status != "filled"
                    else ""
                ),
            }

    def _cancel_staged_order_safe(
        self, broker_order_id: Optional[str], reason: str
    ) -> tuple[bool, list[dict[str, Any]]]:
        """Safely cancel a staged order: software STG-* cancels immediately; live orders require broker confirmation!"""
        sync_events: list[dict[str, Any]] = []
        if not broker_order_id or broker_order_id.startswith("STG-"):
            if broker_order_id and self._is_paper_broker():
                self.broker.cancel_order(broker_order_id)
            return True, sync_events

        try:
            rec = self.db.review_target(broker_order_id)
        except ValueError:
            sync_events.extend(self.sync_broker_orders())
            return False, sync_events

        confirmed, _pending, _failed, evs = self._request_cancel_order(rec, reason)
        sync_events.extend(evs)
        return confirmed, sync_events

    def _withdraw_bot_staged_orders(
        self, bot: BotConfig, reason: str, side: Optional[str] = None
    ) -> list[dict[str, Any]]:
        """P2-2: Cancel staged orders on a bot and persist per-leg immediately so no update is lost on re-read."""
        with self._engine_lock:
            events: list[dict[str, Any]] = []
            if side in (None, "BUY"):
                staged_tr_indices = [tr.index for tr in bot.tranches if tr.status == "staged"]
                for tr_idx in staged_tr_indices:
                    bot = self.db.get_bot(bot.id) or bot
                    tr = next((x for x in bot.tranches if x.index == tr_idx), None)
                    if not tr or tr.status != "staged":
                        continue
                    ok, sync_evs = self._cancel_staged_order_safe(tr.staged_order_id, reason)
                    events.extend(sync_evs)
                    bot = self.db.get_bot(bot.id) or bot
                    tr = next((x for x in bot.tranches if x.index == tr_idx), None)
                    if not tr or not ok or tr.status == "filled":
                        continue
                    tr.status = "filled" if (tr.filled_shares >= tr.planned_shares and tr.planned_shares > 0) else "waiting"
                    tr.staged_order_id = None
                    tr.staged_at = None
                    self.db.save_bot(bot)
                    ev = {
                        "event": "order_withdrawn",
                        "bot_id": bot.id,
                        "bot_name": bot.name,
                        "symbol": bot.symbol,
                        "action": "BUY",
                        "leg": f"B{tr.index}",
                        "price": tr.trigger_price,
                        "reason": reason,
                    }
                    events.append(ev)
                    self._emit("order_withdrawn", ev)

            if side in (None, "SELL"):
                staged_tp_indices = [t.tier for t in bot.tp_tiers if t.status == "staged"]
                for tp_idx in staged_tp_indices:
                    bot = self.db.get_bot(bot.id) or bot
                    t = next((x for x in bot.tp_tiers if x.tier == tp_idx), None)
                    if not t or t.status != "staged":
                        continue
                    ok, sync_evs = self._cancel_staged_order_safe(t.staged_order_id, reason)
                    events.extend(sync_evs)
                    bot = self.db.get_bot(bot.id) or bot
                    t = next((x for x in bot.tp_tiers if x.tier == tp_idx), None)
                    if not t or not ok or t.status == "filled":
                        continue
                    t.status = "filled" if (t.filled_shares >= t.planned_shares and t.planned_shares > 0) else "waiting"
                    t.staged_order_id = None
                    t.staged_at = None
                    if bot.strategy_type == "wide_grid" and bot.total_shares > 0:
                        bot.tp_tiers = compute_tp_tiers(
                            total_shares=bot.total_shares,
                            avg_cost=bot.avg_cost,
                            tp1_pct=bot.tp1_pct,
                            tp2_pct=bot.tp2_pct,
                            trailing_stop_pct=bot.trailing_stop_pct,
                            trailing_high_price=bot.trailing_high_price,
                            trailing_armed=bot.trailing_armed,
                            existing_tiers=bot.tp_tiers,
                            market=self.market,
                            symbol=bot.symbol,
                        )
                    self.db.save_bot(bot)
                    ev = {
                        "event": "order_withdrawn",
                        "bot_id": bot.id,
                        "bot_name": bot.name,
                        "symbol": bot.symbol,
                        "action": "SELL",
                        "leg": f"TP{t.tier}",
                        "price": t.target_price or 0.0,
                        "reason": reason,
                    }
                    events.append(ev)
                    self._emit("order_withdrawn", ev)
            return events

    def withdraw_all_staged_orders(self, reason: str) -> list[dict[str, Any]]:
        """Withdraw all staged orders across every bot."""
        with self._engine_lock:
            events: list[dict[str, Any]] = []
            for bot in self.db.list_bots_safe()[0]:
                events.extend(self._withdraw_bot_staged_orders(bot, reason))
            return events

    def _list_cancellable_orders(
        self,
        *,
        bot_id: Optional[str] = None,
        unverifiable_out: Optional[list[dict[str, str]]] = None,
    ) -> list[OrderRecord]:
        """P2-3 / R3 P3-1: Collect all open orders PLUS any `needs_review` order with a real broker_order_id
        that may still be live at the exchange:
        - Skip a `needs_review` order if a healthy broker poll explicitly confirms it is already terminal
          (`cancelled` / `rejected` / `filled`), e.g. terminal-fractional review orders.
        - Skip a `needs_review` DAY/ATC order when ALL THREE hold: its ET date is strictly before today,
          the broker is healthy, and a successful poll does not list it (record in `unverifiable_out`
          instead of producing false `failed` alarms during kill switch / cycle rollover!).
        - Sweep everything else (same-day, live, missing ET date, non-DAY/ATC, or unhealthy broker).
        """
        seen: set[str] = set()
        out: list[OrderRecord] = []
        for o in self.db.list_open_orders():
            if bot_id is not None and o.bot_id != bot_id:
                continue
            if o.id not in seen:
                seen.add(o.id)
                out.append(o)

        nr_candidates: list[OrderRecord] = []
        for o in self.db.list_needs_review_orders():
            if o.id in seen:
                continue
            if bot_id is not None and o.bot_id != bot_id:
                continue
            bid = (o.broker_order_id or "").strip()
            if not bid or bid.startswith(("MANUAL-", "REJ-")):
                continue
            nr_candidates.append(o)

        if not nr_candidates:
            return out

        nr_updates: dict[str, BrokerOrderUpdate] = {}
        poll_ok = False
        if self.broker.is_healthy():
            try:
                nr_updates = self.broker.sync_open_orders(
                    [str(o.broker_order_id).strip() for o in nr_candidates if o.broker_order_id]
                ) or {}
                poll_ok = bool(self.broker.is_healthy())
            except Exception:
                poll_ok = False

        today_et = (self.get_market_session().et_date_str or "").strip()
        for o in nr_candidates:
            bid = str(o.broker_order_id or "").strip()
            cur = nr_updates.get(bid) if poll_ok else None
            if (cur is not None and cur.status in ("cancelled", "rejected", "filled")
                    and self._owns_broker_account(cur, o)
                    and evidence.owns(o, cur, require_day=True, fallback_day=self._order_et_date(o))
                    and not (cur.unverified_cancel or cur.cancel_evidence_conflict)
                    and cur.cancel_conserved() and evidence.matching_deal_session(o, cur, self._order_et_date(o))):
                continue
            ord_et = (o.effective_et_date or o.submitted_et_date or "").strip()
            if (
                cur is None
                and poll_ok
                and (o.tif or "DAY").upper() in ("DAY", "ATC", "ROD", "IOC", "FOK")
                and ord_et
                and today_et
                and ord_et < today_et
            ):
                if unverifiable_out is not None:
                    unverifiable_out.append(
                        {
                            "order_id": bid or o.id,
                            "symbol": o.symbol,
                            "status": o.status,
                            "et_date": ord_et,
                            "reason": "前日已過期且券商清單未列出之待核對單",
                        }
                    )
                continue
            seen.add(o.id)
            out.append(o)
        return out

    def emergency_cancel_all_open_orders(self, reason: str) -> dict[str, Any]:
        """P1-1 / P0-2 / P2-3 / R3 P3-1 Kill Switch Sweep: Cancel EVERY software-staged leg, clear Tier 3
        pending_reprice, AND cancel EVERY open (or potentially live `needs_review`) broker order.
        """
        with self._engine_lock:
            events = self.withdraw_all_staged_orders(reason)
            for b in self.db.list_bots_safe()[0]:
                if self._reset_bot_tier3_reprice_state(b, clear_attempts=True):
                    self.db.save_bot(b)
                self._halt_etf_baskets(b.id, "帳號急停")
            cancelled: list[str] = []
            cancel_pending: list[str] = []
            failed: list[dict[str, str]] = []
            unverifiable: list[dict[str, str]] = []
            for cand in self._list_cancellable_orders(unverifiable_out=unverifiable):
                # Audit P1-1: re-read fresh row before clearing flags so sync fills from earlier iterations are NEVER overwritten!
                o = self.db.get_order_by_id(cand.id) or cand
                if o.mkt_reprice_requested or (o.comp_id and not o.mkt_reprice_done and o.mkt_reprice_requested):
                    o.user_cancel_requested = True
                    o.mkt_reprice_requested = False
                    o.mkt_reprice_done = True
                    o.updated_at = utc_now_iso()
                    self.db.save_order(o)
                confirmed, pending, cancel_failed, sync_evs = self._request_cancel_order(
                    o, reason, force_through_price_conflict=True)
                events.extend(sync_evs)
                label = o.broker_order_id or o.id
                if confirmed:
                    cancelled.append(label)
                elif cancel_failed:
                    fresh = self.db.get_order_by_id(o.id)
                    failed.append(
                        {
                            "order_id": label,
                            "status": fresh.status if fresh else o.status,
                            "error": (fresh.last_cancel_error if fresh else None) or "撤單請求失敗",
                        }
                    )
                elif pending:
                    cancel_pending.append(label)
                else:
                    fresh = self.db.get_order_by_id(o.id)
                    failed.append({"order_id": label, "status": fresh.status if fresh else o.status})
            # Audit P1-2: also disarm any already-cancelled `best_open` orders awaiting replacement so unlocking
            # Kill Switch can NEVER send a deferred replacement order!
            for cand in self.db.list_orders(limit=500):
                if cand.mkt_reprice_requested and not cand.mkt_reprice_done:
                    fresh = self.db.get_order_by_id(cand.id)
                    if fresh is not None and fresh.mkt_reprice_requested and not fresh.mkt_reprice_done:
                        fresh.user_cancel_requested = True
                        fresh.mkt_reprice_requested = False
                        fresh.mkt_reprice_done = True
                        fresh.updated_at = utc_now_iso()
                        self.db.save_order(fresh)
            if events:
                self._push_notifications(events)
            return {
                "cancelled": len(cancelled),
                "cancel_pending": len(cancel_pending),
                "failed": len(failed),
                "cancelled_ids": cancelled,
                "cancel_pending_ids": cancel_pending,
                "failed_details": failed,
                "unverifiable": unverifiable,
                "events": events,
            }

    # ---------- Strategy Evaluation ----------

    def get_market_session(self, settings: Optional[AppSettings] = None) -> MarketSessionInfo:
        s = settings if settings is not None else self.db.get_settings()
        sess = get_market_session(self.market, open_buffer_minutes=s.open_buffer_minutes)
        return self._apply_market_open_facts(sess)

    def _must_queue_for_rth(self, session: Optional[MarketSessionInfo] = None) -> bool:
        settings = self.db.get_settings()
        sess = session or self.get_market_session()
        if sess.can_execute_rth_now:
            return False
        if self.broker.broker_type in SHIOAJI_ACCOUNT_IDS:
            return True
        return bool(settings.enforce_rth_in_paper)

    def _calc_fees(
        self,
        action: str,
        quantity: int,
        unit_price: float,
        exclude_order_id: Optional[str] = None,
        extra_monthly_vol_usd: float = 0.0,
        symbol: str = "",
        *,
        order_type: Literal["LMT", "MKT"] = "LMT",
        tif: str = "ROD",
        actual_order_lot: Optional[Literal["Common", "IntradayOdd"]] = None,
    ) -> FeeBreakdown:
        settings = self.db.get_settings()
        act_lit: Literal["BUY", "SELL"] = "BUY" if action == "BUY" else "SELL"
        if self.market == "TW":
            return compute_tw_order_fees(
                action=act_lit,
                quantity=quantity,
                unit_price=unit_price,
                symbol=symbol,
                tw_fee_discount=settings.tw_fee_discount,
                tw_odd_lot_min_fee_twd=settings.tw_odd_lot_min_fee_twd,
                tw_common_lot_min_fee_twd=settings.tw_common_lot_min_fee_twd,
                tw_stock_tax_rate_pct=settings.tw_stock_tax_rate_pct,
                tw_etf_tax_rate_pct=settings.tw_etf_tax_rate_pct,
                order_type=order_type,
                tif=tif,
                actual_order_lot=actual_order_lot,
            )
        monthly_used = (
            self.db.get_monthly_traded_volume_usd(exclude_order_id=exclude_order_id)
            + max(float(extra_monthly_vol_usd), 0.0)
        )
        return compute_order_fees(
            action=act_lit,
            quantity=quantity,
            unit_price=unit_price,
            monthly_used_before_usd=monthly_used,
            monthly_cap_usd=settings.monthly_fee_cap_usd,
            promo_fee_rate_pct=settings.fee_rate_pct,
            overflow_fee_rate_pct=settings.overflow_fee_rate_pct,
            overflow_min_fee_usd=settings.overflow_min_fee_usd,
            taf_per_share_usd=settings.taf_fee_per_share_usd,
            taf_max_usd=settings.taf_max_fee_usd,
            sec_rate_per_million=settings.sec_fee_rate_per_million,
        )

    @staticmethod
    def _bot_in_reject_backoff(bot: BotConfig) -> bool:
        if not bot.reject_backoff_until:
            return False
        try:
            until = datetime.fromisoformat(bot.reject_backoff_until)
            if until.tzinfo is None:
                until = until.replace(tzinfo=timezone.utc)
            return datetime.now(timezone.utc) < until
        except Exception:
            return False

    def _record_bot_rejection(
        self,
        bot: BotConfig,
        reason: str,
        *,
        side: str = "BUY",
        category: Optional[str] = None,
        error_code: str = "",
    ) -> Optional[dict[str, Any]]:
        """P0-2 + Self-Recovery + R1-P1-2 + Wave 1 (4): classify first. Only BUY-side `other` rejections escalate
        backoff and enter the recoverable cooldown (which suspends NEW BUYS only). SELL / protective exits use an
        independent short backoff and NEVER pause the bot. NEVER overwrites an existing user/legacy pause!
        """
        cat = category or classify_rejection(reason, error_code)
        side_u = (side or "BUY").upper()
        if side_u == "SELL" or not is_counting_rejection(cat):
            self._record_side_rejection(bot, reason, side_u, cat)
            return None
        bot.last_reject_category = cat
        bot.consecutive_rejects = int(bot.consecutive_rejects or 0) + 1
        bot.last_reject_reason = reason[:240]
        exp = min(max(bot.consecutive_rejects - 1, 0), 10)
        backoff_sec = min(30 * (2 ** exp), 600)
        now_dt = datetime.now(timezone.utc)
        bot.reject_backoff_until = (now_dt + timedelta(seconds=backoff_sec)).isoformat()
        # R1-P1-2: If the user (or legacy state) ALREADY paused this bot, NEVER convert it into auto-resuming cooldown!
        if (bot.is_paused or bot.status == "paused") and bot.pause_reason != "auto_reject_cooldown":
            return None
        if bot.consecutive_rejects >= 3:
            bot.is_paused = True
            bot.status = "paused"
            bot.pause_reason = "auto_reject_cooldown"
            rec_exp = min(max(int(bot.auto_recovery_attempts or 0), 0), 3)
            cooldown_min = min(15 * (2 ** rec_exp), 120)
            bot.auto_resume_at = (now_dt + timedelta(minutes=cooldown_min)).isoformat()
            ev = {
                "event": "bot_paused_rejections",
                "bot_id": bot.id,
                "bot_name": bot.name,
                "symbol": bot.symbol,
                "auto_resume_at": bot.auto_resume_at,
                "cooldown_minutes": cooldown_min,
                "reason": (
                    f"連續 {bot.consecutive_rejects} 次遭{self._broker_zh()}拒單，已暫停新買進進入安全冷卻（停利／移動停利出場保護持續運作），"
                    f"將於 {cooldown_min} 分鐘後自動檢查{'行情' if self._is_paper_broker() else '券商與行情'}安全恢復（最近原因：{reason}）"
                ),
            }
            self._emit("bot_paused_rejections", ev)
            self._push_notifications([ev])
            return ev
        return None

    def _attempt_safe_bot_auto_recovery(
        self, bot: BotConfig, settings: AppSettings
    ) -> Optional[dict[str, Any]]:
        """Safely auto-recover a bot paused ONLY by `auto_reject_cooldown` once cooldown elapses & health passes.
        NEVER auto-resumes user-paused bots (`pause_reason == 'user'` or legacy `None`)!
        """
        if not (bot.is_paused or bot.status == "paused"):
            return None
        if bot.pause_reason != "auto_reject_cooldown":
            return None
        now_dt = datetime.now(timezone.utc)
        if not bot.auto_resume_at:
            bot.auto_resume_at = (now_dt + timedelta(minutes=15)).isoformat()
            self.db.save_bot(bot)
            return None
        try:
            resume_dt = datetime.fromisoformat(bot.auto_resume_at)
            if resume_dt.tzinfo is None:
                resume_dt = resume_dt.replace(tzinfo=timezone.utc)
        except Exception:
            bot.auto_resume_at = (now_dt + timedelta(minutes=15)).isoformat()
            self.db.save_bot(bot)
            return None
        if now_dt < resume_dt:
            return None

        # Pre-recovery safety invariants: never resume under kill switch, offline broker, or unresolved orders!
        if self.is_kill_switch_active(settings):
            return None
        if not self._is_paper_broker() and not self.broker.is_healthy():
            return None
        blocking_orders = [
            o
            for o in self.db.list_open_orders() + self.db.list_needs_review_orders()
            if o.bot_id == bot.id
            and o.status in ("unknown", "needs_review", "pending_submit", "cancel_pending")
        ]
        if blocking_orders:
            return None
        try:
            q = self.broker.get_quote(bot.symbol)
        except Exception:
            return None
        session = self.get_market_session()
        if not self._is_quote_tradable(q, require_rth_ready=session.is_rth):
            return None

        # Safe to resume! Escalate auto_recovery_attempts (resets to 0 on next confirmed fill or manual resume)
        bot.is_paused = False
        bot.pause_reason = None
        bot.auto_resume_at = None
        bot.consecutive_rejects = 0
        bot.reject_backoff_until = None
        bot.sell_consecutive_rejects = 0
        bot.sell_reject_backoff_until = None
        bot.auto_recovery_attempts = int(bot.auto_recovery_attempts or 0) + 1
        bot.status = self._derive_active_bot_status(bot)
        # R1-P1-3 & P3-5: Preserve original anti-crash anchor across automated recovery AND clear stale resting order cap!
        self._reset_bot_tier3_reprice_state(bot, clear_attempts=True, preserve_anchor=True)
        self._reset_tier3_resting_order_reprice_cap(bot)
        self.db.save_bot(bot)
        ev = {
            "event": "bot_auto_recovered",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": bot.symbol,
            "attempt": bot.auto_recovery_attempts,
            "reason": (
                f"冷卻期結束且{'' if self._is_paper_broker() else '券商連線、'}即時報價（{self._cur()}{q.price:.2f}）與帳務無異常，"
                f"已自動安全恢復運作（第 {bot.auto_recovery_attempts} 次自癒）"
            ),
        }
        self._emit("bot_auto_recovered", ev)
        self._push_notifications([ev])
        ev["_notified"] = True
        return ev

    def _handle_buy_trigger(
        self,
        bot: BotConfig,
        tranche,
        quote: Quote,
        reason: str,
        *,
        allow_offhours_queue: bool = False,
    ) -> Optional[dict[str, Any]]:
        settings = self.db.get_settings()
        if self.is_kill_switch_active(settings) or bot.is_paused or bot.status == "paused" or bot.buy_paused:
            return None
        if self._bot_in_reject_backoff(bot):
            return None
        session = self.get_market_session()
        must_queue = self._must_queue_for_rth(session)
        is_immediate = bool(getattr(tranche, "immediate_cap_pct", None))
        if must_queue and (self.market == "TW" or is_immediate):
            # Wave 2 (A1/A5): the tranche itself is the intent. TW rests a real ROD at 08:30; an "immediate first
            # tranche" re-places itself every trading day at its own daily cap — no compensation row needed.
            return None
        buy_quote_ok = (
            self._is_quote_usable_for_offhours_planning(quote)
            if (allow_offhours_queue and must_queue and not session.is_rth)
            else self._is_quote_tradable(quote, require_rth_ready=session.is_rth)
        )
        if not buy_quote_ok:
            return None
        if self.db.has_queued_compensation_for_leg(bot.id, "BUY", "tranche", tranche.index):
            return None
        rem_qty = self._remaining_tranche_shares(bot, tranche)
        if rem_qty <= 0:
            return None
        if self._disposition_blocks_buy(bot.symbol, rem_qty):
            self._sync_bot_disposition_hold(bot, True)
            return None

        monitor_price = (
            quote.extended_price
            if (
                not quote.is_override
                and not session.is_rth
                and quote.extended_price
                and quote.extended_price > 0
            )
            else quote.price
        )
        limit_price = self._round_market_price(
            monitor_price * (1.0 + bot.slippage_limit_pct / 100.0),
            bot.symbol,
            "up",
            clamp_limits=not must_queue,
            clamp_action="BUY",
        )
        if is_immediate:
            # 立即進場第 1 批: never above today's reference x (1 + cap%) (never cancelled by a gap either)
            limit_price = min(limit_price, self._immediate_cap(bot, tranche, quote, session))
        eff_qty = rem_qty
        _, _, other_open_buy_gross = self._get_buy_reservations()
        fees = self._calc_fees(
            "BUY",
            eff_qty,
            limit_price,
            extra_monthly_vol_usd=other_open_buy_gross,
            symbol=bot.symbol,
        )
        gate = self._evaluate_buy_cash_gate(
            fees.buy_cash_reserve_net,
            candidate_gross_usd=fees.gross_order_value_usd,
            symbol=bot.symbol,
            notify_on_block=True,
        )
        if not gate["allowed"]:
            return None

        if must_queue:
            comp = QueuedCompensationOrder(
                id=f"comp-{uuid.uuid4().hex[:8]}",
                source="bot",
                bot_id=bot.id,
                bot_name=bot.name,
                symbol=bot.symbol,
                action="BUY",
                leg_type="tranche",
                leg_index=tranche.index,
                cycle_count=bot.cycle_count,
                quantity=rem_qty,
                budget_cap_usd=tranche.allocated_usd,
                original_trigger_price=round(monitor_price, 2),
                max_chase_pct=settings.max_buy_gap_chase_pct,
                # Wave 2 (A1): the grid leg's own target is the cap; a gap above it rests AT the cap (never cancelled)
                max_buy_limit_price=self._round_market_price(
                    float(tranche.trigger_price) * (1.0 + bot.slippage_limit_pct / 100.0),
                    bot.symbol,
                    "down",
                    clamp_limits=False,
                ),
                slippage_limit_pct=bot.slippage_limit_pct,
                tif=self._default_tif(),
                execution_mode=bot.execution_mode,
                reason=f"[{session.label_zh}] {reason}",
                queued_session=session.session,
                scheduled_open_tw=session.next_rth_exec_tw,
                target_et_date=target_trading_date_for_session(session, self.market) or None,
                created_at=utc_now_iso(),
            )
            if self.market == "TW":
                spot_receipt.schedule_tw_comp(comp, session)
            self.db.save_compensation_order(comp)
            self._emit("compensation_queued", comp.model_dump())
            return {"event": "compensation_queued", "compensation": comp.model_dump()}

        # Wave 2 (A10): whole lots + odd remainder are sent together (stops only at an unclear leg)
        _ = allow_offhours_queue
        return self._execute_buy_all_legs(bot, tranche, rem_qty, limit_price, reason)

    def _handle_sell_trigger(
        self, bot: BotConfig, tier, quote: Quote, reason: str
    ) -> Optional[dict[str, Any]]:
        settings = self.db.get_settings()
        if self.is_kill_switch_active(settings):
            return None
        # Wave 1 (4): protective exits are NEVER blocked by BUY-side rejections / BUY backoff / buy cooldown
        if (bot.is_paused or bot.status == "paused") and not self._is_exit_only_cooldown(bot):
            return None
        if self._bot_in_sell_reject_backoff(bot):
            return None
        session = self.get_market_session()
        # Wave 1 (5): stream heartbeat keeps exits alive on a no-print (locked limit-down / illiquid) symbol
        if not self._is_quote_exit_tradable(quote, session):
            return None
        if self.db.has_queued_compensation_for_leg(bot.id, "SELL", "tp_tier", tier.tier):
            return None
        if self.market == "TW" and self._must_queue_for_rth(session):
            return None  # Wave 2 (A5): TW take-profits rest as real ROD orders from 08:30 (no compensation rows)
        free_sell = self._get_free_bot_sell_shares(bot)
        qty = min(self._remaining_tier_shares(bot, tier), free_sell)
        if qty <= 0:
            return None

        monitor_price = (
            quote.extended_price
            if (
                not quote.is_override
                and not session.is_rth
                and quote.extended_price
                and quote.extended_price > 0
            )
            else quote.price
        )
        is_trailing = tier.tier == 3
        must_queue_sell = self._must_queue_for_rth(session)
        eff_slip = max(bot.slippage_limit_pct, 0.5) if is_trailing else bot.slippage_limit_pct
        limit_price = self._round_market_price(
            monitor_price * (1.0 - eff_slip / 100.0),
            bot.symbol,
            "down",
            clamp_limits=not must_queue_sell,
            clamp_action="SELL",
        )
        if must_queue_sell:
            # P3-3: Round-trip cost floor includes TW securities transaction tax (0.3% stock / 0.1% ETF / 0% bond ETF)!
            roundtrip_rate = self._effective_roundtrip_cost_rate(settings, bot.symbol)
            # P0-6: Tier 3 Trailing Stop MUST NOT enforce avg-cost floor or lock at old price on gap-down!
            cost_floor = (
                None
                if is_trailing
                else (
                    self._round_market_price(
                        bot.avg_cost * (1.0 + roundtrip_rate),
                        bot.symbol,
                        "up",
                        clamp_limits=False,
                    )
                    if (settings.protect_sell_avg_cost and bot.avg_cost > 0)
                    else None
                )
            )
            orig_ref = (
                self._round_market_price(tier.target_price, bot.symbol, "nearest", clamp_limits=False)
                if (tier.target_price and tier.target_price > 0 and tier.tier in (1, 2))
                else self._round_market_price(monitor_price, bot.symbol, "nearest", clamp_limits=False)
            )
            comp = QueuedCompensationOrder(
                id=f"comp-{uuid.uuid4().hex[:8]}",
                source="bot",
                bot_id=bot.id,
                bot_name=bot.name,
                symbol=bot.symbol,
                action="SELL",
                order_type="LMT",
                leg_type="tp_tier",
                leg_index=tier.tier,
                cycle_count=bot.cycle_count,
                is_trailing_stop=is_trailing,
                quantity=qty,
                budget_cap_usd=0.0,
                original_trigger_price=orig_ref,
                max_chase_pct=settings.max_buy_gap_chase_pct,
                max_drop_pct=settings.max_sell_gap_drop_pct,
                min_sell_floor_price=cost_floor,
                slippage_limit_pct=eff_slip,
                tif=self._default_tif(),
                execution_mode=bot.execution_mode,
                reason=f"[{session.label_zh}] {reason}",
                queued_session=session.session,
                scheduled_open_tw=session.next_rth_exec_tw,
                target_et_date=target_trading_date_for_session(session, self.market) or None,
                created_at=utc_now_iso(),
            )
            if self.market == "TW":
                spot_receipt.schedule_tw_comp(comp, session)
            self.db.save_compensation_order(comp)
            self._emit("compensation_queued", comp.model_dump())
            return {"event": "compensation_queued", "compensation": comp.model_dump()}

        # Wave 2 (A10): send whole lots + odd remainder together
        return self._execute_sell_all_legs(bot, tier, qty, limit_price, reason, quote)

    def _apply_buy_fill(
        self,
        bot: BotConfig,
        tranche,
        delta_qty: int,
        fill_p: float,
        order: OrderRecord,
        is_complete: bool = True,
        delta_gross_usd: Optional[float] = None,
        delta_fee_usd: Optional[float] = None,
    ) -> dict[str, Any]:
        """Settle newly confirmed BUY shares atomically (exact delta fee + preserves is_paused + alerts negative cash)."""
        if bot.custom_etf_id:
            return self._apply_etf_bot_buy_fill(
                bot, tranche, delta_qty, fill_p, order, is_complete, delta_gross_usd, delta_fee_usd
            )
        settings = self.db.get_settings()
        gross = cents(delta_gross_usd) if delta_gross_usd is not None else cents(allocate(fill_p, delta_qty))
        if delta_fee_usd is None:
            fees_fb = self._calc_fees("BUY", delta_qty, fill_p, exclude_order_id=order.id, symbol=order.symbol)
            fee_amt = fees_fb.total_fees_usd
        else:
            fee_amt = cents(delta_fee_usd)
        net_outflow = cents(gross, fee_amt)

        bot.pure_cost = cents(held_gross(bot, bot.total_shares), gross)
        new_shares = bot.total_shares + delta_qty
        bot.total_shares = new_shares
        bot.total_cost_basis = cents(bot.total_cost_basis, net_outflow)
        bot.avg_cost = cents(allocate(bot.pure_cost, 1, new_shares))
        bot.fees_paid_usd = cents(bot.fees_paid_usd, fee_amt)
        # P0-1: Reset reject counter & auto-recovery backoff ONLY upon confirmed exchange fill!
        bot.consecutive_rejects = 0
        bot.reject_backoff_until = None
        bot.sell_consecutive_rejects = 0
        bot.sell_reject_backoff_until = None
        bot.last_reject_reason = ""
        bot.auto_recovery_attempts = 0

        reset_tp_after_rebuy = False
        # Red-team P1-1: a buy that fills while Tier 3 is `exiting` (late fill / race with the cancel) must NOT reset
        # the trailing stop or rebuild the tiers from scratch — that orphaned the working exit orders. The new shares
        # simply join the protective exit (Tier 3 keeps `exiting`, its orders and its stop line).
        exiting_now = self._bot_exit_active(bot)
        if bot.trailing_armed and not exiting_now:
            bot.trailing_armed = False
            bot.trailing_high_price = fill_p
            reset_tp_after_rebuy = True
        elif not bot.trailing_armed:
            bot.trailing_high_price = max(bot.trailing_high_price, fill_p)

        # P1-2: NEVER overwrite is_paused / paused status when an in-flight order fills!
        if not bot.is_paused:
            bot.status = "trailing" if (exiting_now and bot.trailing_armed) else "holding"
        else:
            bot.status = "paused"

        # P1-12 & P0-2: Only mutate tranche state if order belongs to the current cycle,
        # AND NEVER unlock tranche to `waiting` while a sibling multi-leg BUY order is still open!
        same_cycle = order.cycle_count is None or order.cycle_count == bot.cycle_count
        if tranche is not None and same_cycle:
            tranche.filled_shares = tranche.filled_shares + delta_qty
            tranche.fill_price = fill_p
            tranche.filled_at = utc_now_iso()
            open_sibs = self._open_buy_orders_for_tranche(
                bot.id, tranche.index, bot.cycle_count, exclude_order_id=order.id
            )
            if open_sibs:
                any_unk = any(s.status in ("unknown", "needs_review") for s in open_sibs)
                tranche.status = "unknown" if any_unk else "submitted"
                tranche.staged_order_id = open_sibs[0].broker_order_id or open_sibs[0].id
            elif tranche.filled_shares >= tranche.planned_shares and tranche.planned_shares > 0:
                # P2-5: Only mark tranche `filled` when cumulative filled_shares >= planned_shares!
                tranche.status = "filled"
                tranche.staged_order_id = None
                tranche.staged_at = None
                tranche.immediate_cap_pct = None  # Wave 2 (A1): the immediate intent is complete
            elif is_complete:
                tranche.status = "waiting"
                tranche.staged_order_id = None
                tranche.staged_at = None
            if tranche.index == 1 and not bot.t1_anchor_price:
                bot.t1_anchor_price = fill_p
                if bot.anchor_mode == "deep_dip":
                    fee_rate = self._effective_buy_fee_rate(settings)
                    recalc = compute_tranche_plan(
                        budget_usd=bot.budget_usd,
                        tranche_weights=bot.tranche_weights,
                        buy_drops_pct=bot.buy_drops_pct,
                        anchor_mode="deep_dip",
                        reference_high=bot.reference_high,
                        current_price=fill_p,
                        t1_anchor_price=fill_p,
                        fee_rate=fee_rate,
                        market=self.market,
                        symbol=bot.symbol,
                    )
                    for idx in range(1, min(len(bot.tranches), len(recalc))):
                        if bot.tranches[idx].status == "waiting":
                            bot.tranches[idx].trigger_price = recalc[idx].trigger_price
                            bot.tranches[idx].planned_shares = recalc[idx].planned_shares

        if bot.strategy_type == "wide_grid":
            bot.tp_tiers = compute_tp_tiers(
                total_shares=bot.total_shares,
                avg_cost=bot.avg_cost,
                tp1_pct=bot.tp1_pct,
                tp2_pct=bot.tp2_pct,
                trailing_stop_pct=bot.trailing_stop_pct,
                trailing_high_price=bot.trailing_high_price,
                trailing_armed=bot.trailing_armed,
                existing_tiers=None if reset_tp_after_rebuy else bot.tp_tiers,
                market=self.market,
                symbol=bot.symbol,
            )

        # P1-4: Allow negative cash balance so overdrafts are NEVER silently masked by max(..., 0)!
        pools = self.db.get_pools()
        pools.broker_cash_usd = cents(pools.broker_cash_usd, -net_outflow)
        self.db.save_pools(pools)
        self.db.save_bot(bot)

        if pools.broker_cash_usd < 0:
            overdraft_ev = {
                "event": "cash_overdraft_alert",
                "broker_cash_usd": pools.broker_cash_usd,
                "order_id": order.id,
                "message": f"買進 {order.symbol} {delta_qty} 股後{self._pool_zh()}帳上現金為負數 ({self._cur()}{pools.broker_cash_usd:,.2f})！已鎖定新買單，{self._overdraft_check_zh()}",
            }
            logger.critical("Cash overdraft detected after BUY fill %s: %s%.2f", order.id, self._cur(), pools.broker_cash_usd)
            self._emit("cash_overdraft_alert", overdraft_ev)
            self._push_notifications([overdraft_ev])

        ev_type = "order_filled" if is_complete else "order_partial_filled"
        self._emit(ev_type, {"order": order.model_dump(), "bot": bot.model_dump(), "delta_qty": delta_qty})
        return {"event": ev_type, "order": order.model_dump(), "bot": bot.model_dump(), "delta_qty": delta_qty}

    def _apply_sell_fill(
        self,
        bot: BotConfig,
        tier,
        delta_qty: int,
        fill_p: float,
        order: OrderRecord,
        quote: Quote,
        is_complete: bool = True,
        delta_gross_usd: Optional[float] = None,
        delta_fee_usd: Optional[float] = None,
        sale_replay=None,
    ) -> dict[str, Any]:
        """Settle newly confirmed SELL shares atomically (overfill-safe + exact delta fee + preserves is_paused)."""
        if bot.custom_etf_id:
            return self._apply_etf_bot_sell_fill(
                bot, tier, delta_qty, fill_p, order, is_complete, delta_gross_usd, delta_fee_usd, sale_replay
            )
        settings = self.db.get_settings()
        fee_rate = self._effective_buy_fee_rate(settings)
        total_gross = cents(delta_gross_usd) if delta_gross_usd is not None else cents(allocate(fill_p, delta_qty))
        if delta_fee_usd is None:
            sell_fees_fb = self._calc_fees(
                "SELL", delta_qty, fill_p, exclude_order_id=order.id, symbol=bot.symbol
            )
            total_fee = sell_fees_fb.total_fees_usd
        else:
            total_fee = cents(delta_fee_usd)

        # P0-5: If broker filled MORE shares than bot currently holds, NEVER drop cash silently!
        overfill_qty = max(delta_qty - bot.total_shares, 0)
        qty = min(delta_qty, bot.total_shares)
        overfill_gross, overfill_fee = self.db.attribute_sale(order, delta_qty, qty, total_gross, total_fee)

        if overfill_qty > 0:
            overfill_net = cents(overfill_gross, -overfill_fee)
            pools_ov = self.db.get_pools()
            pools_ov.broker_cash_usd = cents(pools_ov.broker_cash_usd, overfill_net)
            self.db.save_pools(pools_ov)
            ov_entry = CashflowEntry(
                id=f"cf-{uuid.uuid4().hex[:8]}",
                bot_id=bot.id,
                bot_name=bot.name,
                symbol=bot.symbol,
                cycle_count=bot.cycle_count,
                tier_label=f"⚠️ 超額賣出補帳 ({overfill_qty}股)",
                shares_sold=overfill_qty,
                avg_cost=0.0,
                sell_price=fill_p,
                gross_proceeds_usd=overfill_gross,
                fee_usd=overfill_fee,
                realized_profit_usd=0.0,
                principal_returned_usd=overfill_net,
                profit_skimmed_usd=0.0,
                profit_compounded_usd=0.0,
                created_at=utc_now_iso(),
            )
            self.db.save_ledger_entry(ov_entry)
            alert_ev = {
                "event": "sell_overfill_alert",
                "bot_id": bot.id,
                "symbol": bot.symbol,
                "overfill_qty": overfill_qty,
                "credited_cash_usd": overfill_net,
                "message": f"{bot.name} 賣出成交 {delta_qty} 股超出帳上持股 {qty} 股（超賣 {overfill_qty} 股）；賣出款 {self._cur()}{overfill_net:,.2f} 已入帳{self._pool_zh()}，{'請核對本機模擬持股與手動現股！' if self._is_paper_broker() else '請立即核對券商庫存與手動現股！'}",
            }
            logger.critical(alert_ev["message"])
            self._emit("sell_overfill_alert", alert_ev)
            self._push_notifications([alert_ev])
            if qty <= 0:
                ev_type = "order_filled" if is_complete else "order_partial_filled"
                return {
                    "event": ev_type,
                    "order": order.model_dump(),
                    "bot": bot.model_dump(),
                    "ledger": ov_entry.model_dump(),
                    "delta_qty": delta_qty,
                    "overfill_qty": overfill_qty,
                }
            bot_fee = cents(total_fee, -overfill_fee)
            bot_gross = cents(total_gross, -overfill_gross)
        else:
            bot_fee = total_fee
            bot_gross = total_gross

        prev_shares = bot.total_shares
        sold_basis = sale_replay.sale_basis if sale_replay else (
            allocate(bot.total_cost_basis, qty, prev_shares)
            if (bot.total_cost_basis > 0 and prev_shares > 0)
            else allocate(bot.avg_cost, qty)
        )
        effective_unit_cost = allocate(sold_basis, 1, qty, 4) if qty > 0 else bot.avg_cost

        # P1-15 / M14: Pass exact `gross_proceeds_override=bot_gross` and `cost_basis_override=sold_basis`
        # so partial/split fills match C++ `sold_basis` without 4dp `effective_unit_cost` round-trip drift!
        skim = compute_profit_skim(
            shares_sold=qty,
            avg_cost=effective_unit_cost,
            sell_price=fill_p,
            skim_ratio_pct=bot.skim_ratio_pct,
            fee_rate=fee_rate,
            total_fee_override=bot_fee,
            gross_proceeds_override=bot_gross,
            cost_basis_override=sold_basis,
        )
        pools = self.db.get_pools()
        cumulative, skim_delta = cumulative_skim(order, bot, pools, skim["realized_profit_usd"])
        skim["profit_skimmed_usd"] = skim_delta
        skim["profit_compounded_usd"] = cents(
            skim["net_proceeds_usd"], -skim["principal_returned_usd"], -skim_delta
        )

        entry = CashflowEntry(
            id=f"cf-{uuid.uuid4().hex[:8]}",
            bot_id=bot.id,
            bot_name=bot.name,
            symbol=bot.symbol,
            cycle_count=bot.cycle_count,
            tier_label=(
                f"{tier.label}（部分成交）"
                if (tier and not is_complete)
                else (tier.label if tier else "手動停利賣出")
            ),
            shares_sold=qty,
            avg_cost=sale_replay.sale_average if sale_replay else bot.avg_cost,
            sell_price=fill_p,
            gross_proceeds_usd=skim["gross_proceeds_usd"],
            fee_usd=skim["fee_usd"],
            realized_profit_usd=skim["realized_profit_usd"],
            principal_returned_usd=skim["principal_returned_usd"],
            profit_skimmed_usd=skim["profit_skimmed_usd"],
            profit_compounded_usd=skim["profit_compounded_usd"],
            created_at=utc_now_iso(),
        )
        self.db.save_ledger_entry(entry)

        pools.broker_cash_usd = cents(pools.broker_cash_usd, skim["net_proceeds_usd"], -skim_delta)
        pools.skimmed_cash_pool_usd = max(0, cents(pools.skimmed_cash_pool_usd, skim_delta))
        self.db.save_pools(pools)

        if sale_replay:
            sale_replay.apply_remaining(bot)
        else:
            bot.pure_cost = gross_after_sale(bot, prev_shares, qty)
            bot.total_cost_basis = max(0, cents(bot.total_cost_basis, -sold_basis)) if prev_shares > qty else 0
        bot.total_shares = prev_shares - qty
        bot.realized_profit_usd = cents(bot.realized_profit_usd, skim["realized_profit_usd"])
        bot.skimmed_profit_usd = max(0, cents(bot.skimmed_profit_usd, skim_delta))
        bot.fees_paid_usd = cents(bot.fees_paid_usd, skim["fee_usd"])
        order.booked_realized_profit_usd = cumulative
        order.booked_skimmed_profit_usd = max(0, cents(order.booked_skimmed_profit_usd, skim_delta))
        self.db.save_order(order)
        # P0-1: Reset reject counter & auto-recovery backoff upon confirmed exchange fill!
        bot.consecutive_rejects = 0
        bot.reject_backoff_until = None
        bot.sell_consecutive_rejects = 0
        bot.sell_reject_backoff_until = None
        bot.last_reject_reason = ""
        bot.auto_recovery_attempts = 0

        # P1-3: Only mutate tier state if this sell order belongs to the current cycle!
        same_cycle = order.cycle_count is None or order.cycle_count == bot.cycle_count
        if tier is not None and same_cycle:
            tier.filled_shares = tier.filled_shares + qty
            tier.fill_price = fill_p
            tier.filled_at = utc_now_iso()
            open_sibs = [o for o in self._open_tier_sell_orders(bot, tier.tier) if o.id != order.id]
            if tier.tier == 3:
                # P1-11 / Wave 2 (A2): shares left after a Tier 3 fill keep the protective exit going (`exiting`)
                if bot.total_shares == 0:
                    tier.status = "filled"
                    tier.exit_active = False
                    tier.staged_order_id = None
                    tier.staged_at = None
                    tier.reprice_attempts = 0
                    tier.reprice_anchor_price = None
                    tier.pending_reprice = False
                    tier.reprice_et_date = None
                    tier.reprice_cooldown_until = None
                elif is_complete:
                    tier.status = self._idle_tier_status(bot, tier, exclude_order_id=order.id)  # type: ignore[assignment]
                    if not open_sibs:
                        tier.staged_order_id = None
                        tier.staged_at = None
                    tier.pending_reprice = False
            elif tier.filled_shares >= tier.planned_shares or (is_complete and self.market != "TW" and not open_sibs):
                tier.status = "filled"
                tier.staged_order_id = None
                tier.staged_at = None
            elif is_complete:
                # Wave 2 (A10): the sibling whole/odd leg may still be working -> stay `submitted`
                tier.status = self._idle_tier_status(bot, tier, exclude_order_id=order.id)  # type: ignore[assignment]
                if not open_sibs:
                    tier.staged_order_id = None
                    tier.staged_at = None
            if open_sibs and is_complete and tier.staged_order_id in (order.id, order.broker_order_id):
                # Red-team P2-5: the filled leg must not stay the tier's staged order: point at the live sibling
                tier.staged_order_id = open_sibs[0].broker_order_id or open_sibs[0].id

        cycle_reset = False
        prev_cycle_num = bot.cycle_count
        if bot.total_shares == 0 and bot.auto_reset_cycle and bot.strategy_type == "wide_grid":
            cycle_reset = True
            # P1-13: Anchor next cycle at exit price `fill_p` on trailing-stop exit so new B1 waits for a fresh dip!
            is_trailing_exit = bool((tier is not None and tier.tier == 3) or bot.trailing_armed)
            new_swing_high = round(fill_p, 2) if is_trailing_exit else round(max(quote.price, fill_p), 2)
            bot.cycle_count += 1
            bot.avg_cost = 0.0
            bot.total_cost_basis = 0.0
            bot.t1_anchor_price = None
            bot.trailing_high_price = 0.0
            bot.trailing_armed = False
            bot.reference_high = new_swing_high
            # Wave 2 (B5): the user's own anchor_mode / buy_drops_pct are kept EXACTLY as configured for the new
            # cycle (the old silent rewrite of deep_dip -> swing_high [6, 13, 21] was removed).
            bot.tranches = compute_tranche_plan(
                budget_usd=bot.budget_usd,
                tranche_weights=bot.tranche_weights,
                buy_drops_pct=bot.buy_drops_pct,
                anchor_mode=bot.anchor_mode,
                reference_high=new_swing_high,
                current_price=quote.price,
                fee_rate=fee_rate,
                market=self.market,
                symbol=bot.symbol,
            )
            bot.tp_tiers = compute_tp_tiers(
                0,
                0.0,
                bot.tp1_pct,
                bot.tp2_pct,
                bot.trailing_stop_pct,
                market=self.market,
                symbol=bot.symbol,
            )
            # P1-2: Preserve paused state!
            bot.status = "paused" if bot.is_paused else "monitoring"
            # P1-12: Immediately cancel old-cycle queued compensations inside the same atomic tx!
            self.db.cancel_compensation_orders_for_bot(
                bot.id, f"第 {prev_cycle_num} 輪已清倉換輪，自動取消舊輪排隊補償單"
            )
        else:
            if bot.strategy_type == "wide_grid" and bot.total_shares > 0:
                t1_done = (not bot.tp_tiers) or bot.tp_tiers[0].status == "filled" or bot.tp_tiers[0].planned_shares == 0
                t2_done = (len(bot.tp_tiers) < 2) or bot.tp_tiers[1].status == "filled" or bot.tp_tiers[1].planned_shares == 0
                if t1_done and t2_done:
                    bot.trailing_armed = True
                    bot.trailing_high_price = max(bot.trailing_high_price, quote.price, fill_p)
                    if not bot.is_paused:
                        bot.status = "trailing"
                bot.tp_tiers = compute_tp_tiers(
                    total_shares=bot.total_shares,
                    avg_cost=bot.avg_cost,
                    tp1_pct=bot.tp1_pct,
                    tp2_pct=bot.tp2_pct,
                    trailing_stop_pct=bot.trailing_stop_pct,
                    trailing_high_price=bot.trailing_high_price,
                    trailing_armed=bot.trailing_armed,
                    existing_tiers=bot.tp_tiers,
                    market=self.market,
                    symbol=bot.symbol,
                )
            elif bot.is_paused:
                bot.status = "paused"

        self.db.save_bot(bot)
        ev_type = "order_filled" if is_complete else "order_partial_filled"
        self._emit(
            ev_type,
            {"order": order.model_dump(), "bot": bot.model_dump(), "ledger": entry.model_dump(), "delta_qty": delta_qty},
        )
        return {
            "event": ev_type,
            "order": order.model_dump(),
            "bot": bot.model_dump(),
            "ledger": entry.model_dump(),
            "delta_qty": delta_qty,
            "_cycle_reset_bot_id": bot.id if cycle_reset else None,
            "_prev_cycle_count": prev_cycle_num if cycle_reset else None,
        }

    def _remember_cycle_cancels(self, bot_id, ids):
        key = "cycle_cancel_pending:" + bot_id
        pending = set(json.loads(self.db.get_kv(key) or "[]"))
        self.db.set_kv(key, json.dumps(sorted(pending | ids)))

    def _resume_cycle_cancels(self):
        events = []
        for bot_id, ids in self.db.pending_cycle_cancels().items():
            bot = self.db.get_bot_checked(bot_id)
            if bot and ids:
                events.extend(self._cancel_old_cycle_open_orders(bot_id, bot.cycle_count - 1, only_pending=True))
        return events

    def _cancel_old_cycle_open_orders(self, bot_id: str, prev_cycle: int, *, only_pending=False) -> list[dict[str, Any]]:
        """P1-12 / P2-3: After a bot exits flat and advances cycle_count, cancel any lingering old-cycle open/live orders."""
        evs: list[dict[str, Any]] = []
        key = "cycle_cancel_pending:" + bot_id
        pending = set(json.loads(self.db.get_kv(key) or "[]"))
        for o in self._list_cancellable_orders(bot_id=bot_id):
            if only_pending and (o.id not in pending or (o.status == "cancel_pending" and o.next_cancel_retry_at)):
                continue
            if o.id in pending or o.cycle_count is None or o.cycle_count <= prev_cycle:
                _, _, _, c_evs = self._request_cancel_order(
                    o, f"第 {prev_cycle} 輪已清倉換輪，自動撤銷舊輪未結委託"
                )
                evs.extend(c_evs)
        if pending:
            with self.db.atomic():
                remaining = set(json.loads(self.db.get_kv(key) or "[]"))
                for oid in pending:
                    row = self.db.get_order_by_id(oid)
                    if row and (row.status in ("filled", "cancelled", "expired", "rejected")
                                or row.filled_quantity >= row.quantity):
                        remaining.discard(oid)
                if remaining:
                    self.db.set_kv(key, json.dumps(sorted(remaining)))
                else:
                    self.db.delete_kv(key)
        return evs

    def _apply_spot_fill(
        self,
        order: OrderRecord,
        delta_qty: int,
        fill_p: float,
        delta_gross_usd: Optional[float] = None,
        delta_fee_usd: Optional[float] = None,
    ) -> dict[str, Any]:
        """Settle newly confirmed manual spot shares atomically (exact delta fee + persistent realized PnL + overdraft alert)."""
        gross = cents(delta_gross_usd) if delta_gross_usd is not None else cents(allocate(fill_p, delta_qty))
        fees = self._calc_fees(
            order.action,
            delta_qty,
            fill_p,
            exclude_order_id=order.id,
            symbol=order.symbol,
            order_type=order.order_type,
            tif=order.tif,
            actual_order_lot=(
                ("IntradayOdd" if int(order.quantity) < 1000 else "Common")
                if self.market == "TW"
                else None
            ),
        )
        fee_amt = cents(delta_fee_usd) if delta_fee_usd is not None else fees.total_fees_usd
        net_settlement = cents(gross, fee_amt) if order.action == "BUY" else cents(gross, -fee_amt)

        pools = self.db.get_pools()
        pos = self.db.get_manual_position(order.symbol)

        if order.action == "BUY":
            # P1-4: Allow negative cash balance so overdrafts are immediately visible & alerted!
            pools.broker_cash_usd = cents(pools.broker_cash_usd, -net_settlement)
            pos = pos or spot_replay.empty_position(order.symbol)
            spot_replay.buy(pos, delta_qty, gross, fee_amt)
            self.db.save_manual_position(pos)
            if pools.broker_cash_usd < 0:
                overdraft_ev = {
                    "event": "cash_overdraft_alert",
                    "broker_cash_usd": pools.broker_cash_usd,
                    "order_id": order.id,
                    "message": f"手動買進 {order.symbol} {delta_qty} 股後{self._pool_zh()}帳上現金為負數 ({self._cur()}{pools.broker_cash_usd:,.2f})！已鎖定新買單，{self._overdraft_check_zh()}",
                }
                logger.critical(overdraft_ev["message"])
                self._emit("cash_overdraft_alert", overdraft_ev)
                self._push_notifications([overdraft_ev])
        else:
            pools.broker_cash_usd = cents(pools.broker_cash_usd, net_settlement)
            sold = min(pos.shares, delta_qty) if pos else 0
            excess = delta_qty - sold
            extra_gross, extra_fee = self.db.attribute_sale(order, delta_qty, sold, gross, fee_amt)
            owned_gross, owned_fee = gross, fee_amt
            if excess > 0:
                extra_net = cents(extra_gross, -extra_fee)
                owned_gross, owned_fee = cents(gross, -extra_gross), cents(fee_amt, -extra_fee)
                self.db.save_ledger_entry(CashflowEntry(
                    id=f"cf-{uuid.uuid4().hex[:8]}", bot_id=order.bot_id or "spot",
                    bot_name=order.bot_name or "手動現股交易", symbol=order.symbol, cycle_count=order.cycle_count or 0,
                    tier_label=f"⚠️ 超額賣出補帳 ({excess}股)", shares_sold=excess, avg_cost=0,
                    sell_price=fill_p, gross_proceeds_usd=extra_gross, fee_usd=extra_fee,
                    realized_profit_usd=0, principal_returned_usd=extra_net,
                    profit_skimmed_usd=0, profit_compounded_usd=0, created_at=utc_now_iso(),
                ))
                self._emit("sell_overfill_alert", {
                    "order_id": order.id, "symbol": order.symbol, "overfill_qty": excess,
                    "credited_cash_usd": extra_net, "message": f"{order.symbol} 超賣 {excess} 股，請核對庫存與帳款。",
                })
            if pos and sold > 0:
                realized = spot_replay.sell(pos, sold, owned_gross, owned_fee)
                order.booked_realized_profit_usd = cents(order.booked_realized_profit_usd, realized)
                fill_id = uuid.uuid4().hex[:8]
                if order.filled_quantity:
                    fill_id = self.db.list_order_fills(order.id)[-1]["id"]
                    self.db.save_order(order)
                # P2-19: Always persist manual realized PnL in dedicated ledger even when selling down to 0 shares!
                self.db.save_manual_realized_pnl(
                    ManualRealizedPnLEntry(
                        id="mpnl-" + fill_id,
                        order_id=order.id,
                        symbol=order.symbol,
                        shares_sold=sold,
                        avg_cost=pos.avg_cost,
                        sell_price=fill_p,
                        gross_proceeds_usd=owned_gross,
                        fee_usd=owned_fee,
                        realized_pnl_usd=realized,
                        created_at=utc_now_iso(),
                    )
                )
                if pos.shares:
                    self.db.save_manual_position(pos)
                else:
                    self.db.delete_manual_position(order.symbol)

        self.db.save_pools(pools)
        fees_out = fees.model_copy(
            update={
                "gross_order_value_usd": gross,
                "total_fees_usd": fee_amt,
                "net_settlement_usd": net_settlement,
                "cash_delta_usd": -net_settlement if order.action == "BUY" else net_settlement,
            }
        )
        self._emit("spot_order_filled", {"order": order.model_dump(), "fees": fees_out.model_dump()})
        return {"fees": fees_out, "broker_cash_usd": pools.broker_cash_usd}

    def _apply_custom_etf_fill(
        self,
        etf: CustomETF,
        order: OrderRecord,
        delta_qty: int,
        fill_p: float,
        delta_gross_usd: Optional[float] = None,
        delta_fee_usd: Optional[float] = None,
        sale_replay=None,
    ) -> dict[str, Any]:
        """Atomically settle newly confirmed Custom ETF constituent shares (cash conservation + exact cost basis + audit ledger)."""
        gross = cents(delta_gross_usd) if delta_gross_usd is not None else cents(allocate(fill_p, delta_qty))
        fees = self._calc_fees(
            order.action,
            delta_qty,
            fill_p,
            exclude_order_id=order.id,
            symbol=order.symbol,
            order_type=order.order_type,
            tif=order.tif,
            actual_order_lot=(
                ("IntradayOdd" if int(order.quantity) < 1000 else "Common")
                if self.market == "TW"
                else None
            ),
        )
        fee_amt = cents(delta_fee_usd) if delta_fee_usd is not None else fees.total_fees_usd
        net_settlement = (
            cents(gross, fee_amt)
            if order.action == "BUY"
            else cents(gross, -fee_amt)
        )

        pools = self.db.get_pools()
        sym = order.symbol.upper().strip()
        const = next((c for c in etf.constituents if c.symbol == sym), None)
        if const is None:
            fb_quote = (
                (TW_ETF_CONSTITUENT_FALLBACK_QUOTES.get(sym) if self.market == "TW" else None)
                or ETF_CONSTITUENT_FALLBACK_QUOTES.get(sym)
                or {}
            )
            const = CustomETFConstituent(
                symbol=sym,
                name_zh=fb_quote.get("name_zh", ""),
                target_weight_pct=0.01,
            )
            etf.constituents.append(const)

        realized = 0.0
        now = utc_now_iso()
        if order.action == "BUY":
            pools.broker_cash_usd = cents(pools.broker_cash_usd, -net_settlement)
            prev_shares = const.shares
            prev_cost = const.total_cost_basis
            new_shares = prev_shares + delta_qty
            new_cost_basis = cents(prev_cost, net_settlement)
            const.pure_cost = cents(held_gross(const, prev_shares), gross)
            new_avg = cents(allocate(const.pure_cost, 1, new_shares))
            const.shares = new_shares
            const.avg_cost = new_avg
            const.total_cost_basis = new_cost_basis
            const.fees_paid_usd = cents(const.fees_paid_usd, fee_amt)
            etf.fees_paid_usd = cents(etf.fees_paid_usd, fee_amt)
            if pools.broker_cash_usd < 0:
                overdraft_ev = {
                    "event": "cash_overdraft_alert",
                    "broker_cash_usd": pools.broker_cash_usd,
                    "order_id": order.id,
                    "message": (
                        f"自組 ETF {etf.ticker} 買進 {sym} {delta_qty} 股後{self._pool_zh()}帳上現金為負數"
                        f" ({self._cur()}{pools.broker_cash_usd:,.2f})！已鎖定新買單，{self._overdraft_check_zh()}"
                    ),
                }
                logger.critical(overdraft_ev["message"])
                self._emit("cash_overdraft_alert", overdraft_ev)
                self._push_notifications([overdraft_ev])
        else:
            pools.broker_cash_usd = cents(pools.broker_cash_usd, net_settlement)
            sell_basis_qty = min(delta_qty, const.shares)
            extra_gross, extra_fee = self.db.attribute_sale(order, delta_qty, sell_basis_qty, gross, fee_amt)
            owned_gross, owned_fee = cents(gross, -extra_gross), cents(fee_amt, -extra_fee)
            if delta_qty > const.shares:
                excess = delta_qty - sell_basis_qty
                self.db.save_ledger_entry(CashflowEntry(
                    id=f"cf-{uuid.uuid4().hex[:8]}", bot_id=etf.id, bot_name=f"自組ETF {etf.ticker}",
                    symbol=sym, cycle_count=1, tier_label=f"⚠️ 超額賣出補帳 ({excess}股)",
                    shares_sold=excess, avg_cost=0, sell_price=fill_p, gross_proceeds_usd=extra_gross,
                    fee_usd=extra_fee, realized_profit_usd=0, principal_returned_usd=cents(extra_gross, -extra_fee),
                    profit_skimmed_usd=0, profit_compounded_usd=0, created_at=now,
                ))
                overfill_ev = {
                    "event": "sell_overfill_alert",
                    "order_id": order.id,
                    "symbol": sym,
                    "message": (
                        f"自組 ETF {etf.ticker} 賣出 {sym} 成交 {delta_qty} 股，超過帳上持股 {const.shares} 股！"
                        + ("請核對本機模擬帳本持股。" if self._is_paper_broker() else "請立即核對券商實際庫存。")
                    ),
                }
                logger.critical(overfill_ev["message"])
                self._emit("sell_overfill_alert", overfill_ev)
                self._push_notifications([overfill_ev])
            sold_cost = sale_replay.sale_basis if sale_replay else (
                allocate(const.total_cost_basis, sell_basis_qty, const.shares)
                if (const.total_cost_basis > 0 and const.shares > 0)
                else allocate(const.avg_cost, sell_basis_qty)
            )
            prev_avg = sale_replay.sale_average if sale_replay else const.avg_cost
            realized = cents(owned_gross, -owned_fee, -sold_cost)
            remaining = max(const.shares - delta_qty, 0)
            if sale_replay:
                sale_replay.apply_remaining(const)
            else:
                const.pure_cost = gross_after_sale(const, const.shares, sell_basis_qty)
                const.total_cost_basis = max(0, cents(const.total_cost_basis, -sold_cost)) if remaining else 0
            const.shares = remaining
            if remaining == 0:
                const.avg_cost = 0.0
            const.realized_pnl_usd = cents(const.realized_pnl_usd, realized)
            const.fees_paid_usd = cents(const.fees_paid_usd, owned_fee)
            etf.realized_pnl_usd = cents(etf.realized_pnl_usd, realized)
            etf.fees_paid_usd = cents(etf.fees_paid_usd, owned_fee)
            order.booked_realized_profit_usd = cents(order.booked_realized_profit_usd, realized)
            self.db.save_order(order)
            if sell_basis_qty:
                self.db.save_ledger_entry(
                    CashflowEntry(
                        id=f"cf-{uuid.uuid4().hex[:8]}",
                        bot_id=etf.id,
                        bot_name=f"自組ETF {etf.ticker}",
                        symbol=sym,
                        cycle_count=1,
                        tier_label=f"自組 ETF {etf.ticker} 賣出 ({sym})",
                        shares_sold=sell_basis_qty,
                        avg_cost=prev_avg,
                        sell_price=fill_p,
                        gross_proceeds_usd=owned_gross,
                        fee_usd=owned_fee,
                        realized_profit_usd=realized,
                        principal_returned_usd=sold_cost,
                        profit_skimmed_usd=0.0,
                        profit_compounded_usd=realized,
                        created_at=now,
                    )
                )

        self.db.save_custom_etf(etf)
        self.db.save_pools(pools)
        fees_out = fees.model_copy(
            update={
                "gross_order_value_usd": gross,
                "total_fees_usd": fee_amt,
                "net_settlement_usd": net_settlement,
                "cash_delta_usd": -net_settlement if order.action == "BUY" else net_settlement,
            }
        )
        self._emit(
            "custom_etf_order_filled",
            {"etf_id": etf.id, "ticker": etf.ticker, "order": order.model_dump(), "fees": fees_out.model_dump()},
        )
        return {
            "fees": fees_out,
            "broker_cash_usd": pools.broker_cash_usd,
            "realized_pnl_usd": realized,
            "etf": etf,
        }

    def _initial_bot_outcome(self, order, result):
        """Resolve placement evidence before reporting an accepted bot order to the caller."""
        update = getattr(result, "initial_update", None)
        if result.status not in ("submitted", "filled") or not result.broker_order_id:
            return None
        order.broker_order_id = result.broker_order_id.strip()
        if update is None:
            if result.status == "filled" and result.fill_price and not within_limit(order, result.fill_price, 1):
                self.db.save_order(order)
                return self._quarantine_fill(order, "成交價格與原限價不符，請核對券商明細。")
            return None
        owns = (self._owns_broker_account(update, order)
                and evidence.owns(order, update, require_day=update.sdk_report and not self._is_paper_broker(),
                                  fallback_day=self._order_et_date(order)))
        if (owns and result.status == "submitted" and evidence.working(update)
                and not update.filled_qty and not update.price_is_tentative):
            return None
        order.status = "submitted"
        order.updated_at = utc_now_iso()
        self.db.save_order(order)
        bound = self._order_for_update(update) if owns else None
        if not bound or bound.id != order.id:
            return self._quarantine_fill(order, "無法核對券商首次回報與本機委託。", update)
        event = self._process_single_order_update(update, placement=True)
        if event:
            return event
        return self._quarantine_fill(order, "券商首次回報尚無法確認委託狀態。", update)

    def _execute_buy(
        self,
        bot: BotConfig,
        tranche,
        quantity: int,
        limit_price: float,
        note: str,
        comp_id: Optional[str] = None,
        idempotency_key: Optional[str] = None,
        *,
        exclude_comp_ids: Optional[set[str]] = None,
        resting: bool = False,
    ) -> dict[str, Any]:
        # P0-1 / P1-2: Check caller deadline & hard in-memory + DB kill-switch choke point before ANY order submission!
        check_mutation_cancelled("_execute_buy")
        if self.is_kill_switch_active():
            return {"event": "blocked_kill_switch", "reason": "帳號急停（Kill Switch）已啟動，已中止送出買單"}
        # Wave 2 (A4): disposition stock needing prepayment -> hold the buy (intent kept, never reserve_earmarking)
        if self._disposition_blocks_buy(bot.symbol, quantity):
            self._sync_bot_disposition_hold(bot, True)
            return {
                "event": "buy_held_disposition",
                "symbol": bot.symbol,
                "reason": f"{bot.symbol} 為需預收款之處置股，暫停買進（意圖保留，解除處置後自動恢復）",
            }
        # P0-7 & P1-5: Verify broker/DB alignment and broker health BEFORE submitting (do NOT count offline as bot reject!)
        unhealthy_ev = self._check_broker_healthy_for_order()
        if unhealthy_ev is not None:
            return unhealthy_ev

        # P1-3: Cancel any matching queued compensation BUY for this tranche to avoid open-time double buy!
        if tranche is not None:
            self.db.cancel_compensation_orders_for_bot(
                bot.id,
                f"第 {tranche.index} 批已觸發送單，自動取消同批排隊補償單",
                action="BUY",
                leg_type="tranche",
                leg_index=tranche.index,
            )

        now = utc_now_iso()
        session = self.get_market_session()
        limit_price = self._round_market_price(
            limit_price, bot.symbol, "down", clamp_limits=True, clamp_action="BUY"
        )
        quantity = self._first_optimal_leg_qty("BUY", quantity, limit_price, bot.symbol)
        if quantity <= 0:
            return {"event": "order_rejected", "message": "買進股數必須大於 0"}
        # P0-6: odd-lot leg priced from the separate odd-lot book (never a common price that never fills).
        # Wave 2: a RESTING order sits exactly at its own target (never lifted above the buy cap).
        if self.market == "TW" and quantity < 1000 and not resting:
            try:
                ref_q = self.broker.get_quote(bot.symbol)
                limit_price = self._tw_odd_lot_adjusted_limit("BUY", quantity, bot.symbol, limit_price, float(ref_q.price or 0))
            except Exception:
                logger.debug("Odd-lot BUY repricing skipped for %s", bot.symbol)
        eff_tif = self._default_tif()
        tw_lot_b: Optional[Literal["Common", "IntradayOdd"]] = (
            ("IntradayOdd" if quantity < 1000 else "Common") if self.market == "TW" else None
        )
        est_fees = self._calc_fees(
            "BUY",
            quantity,
            limit_price,
            symbol=bot.symbol,
            order_type="LMT",
            tif=eff_tif,
            actual_order_lot=tw_lot_b,
        )
        order = OrderRecord(
            id=f"ord-{uuid.uuid4().hex[:8]}",
            broker_order_id="",
            broker_type=self.broker.broker_type,
            bot_id=bot.id,
            bot_name=bot.name,
            leg_type="tranche" if tranche is not None else "manual_bot",
            leg_index=tranche.index if tranche is not None else 0,
            cycle_count=bot.cycle_count,
            comp_id=comp_id,
            idempotency_key=idempotency_key,
            symbol=bot.symbol,
            action="BUY",
            order_type="LMT",
            tif=eff_tif,
            quantity=quantity,
            filled_quantity=0,
            cum_filled_value_usd=0.0,
            booked_fee_usd=0.0,
            limit_price=limit_price,
            fill_price=None,
            notional_usd=est_fees.gross_order_value_usd,
            fee_usd=est_fees.total_fees_usd,
            status="pending_submit",
            submitted_et_date=session.et_date_str,
            effective_et_date=self._effective_order_date_for_session(session),
            note=note,
            created_at=now,
            updated_at=now,
        )
        # P0-2 / P1-3 / P1-5: Persist intent & lock tranche BEFORE calling _submit_order (final kill gate)!
        if self.is_kill_switch_active():
            return {"event": "blocked_kill_switch", "reason": "緊急急停啟動中，禁止買進"}
        with self.db.atomic():
            self.db.save_order(order)
            if tranche is not None:
                tranche.status = "submitted"
                tranche.staged_order_id = order.id
                tranche.staged_at = now
                self.db.save_bot(bot)

        try:
            res = self._submit_order(
                BrokerOrderRequest(
                    symbol=bot.symbol,
                    action="BUY",
                    quantity=quantity,
                    limit_price=limit_price,
                    order_type="LMT",
                    tif=eff_tif,
                ),
                order_id=order.id,
                exclude_comp_id=comp_id,
                exclude_comp_ids=exclude_comp_ids,
                exclude_staged_bot_leg=(bot.id, tranche.index) if tranche is not None else None,
            )
            evidence.record_placement(self.db, order, res)
        except (_KillSwitchBlockedOrder, _InsufficientFundsBlockedOrder, MutationCancelledError) as exc:
            self._rollback_unsent_order(
                order.id,
                bot_id=bot.id if tranche is not None else None,
                leg_type="tranche" if tranche is not None else None,
                leg_index=tranche.index if tranche is not None else None,
            )
            if isinstance(exc, MutationCancelledError):
                raise
            if isinstance(exc, _InsufficientFundsBlockedOrder):
                # Safe self-recovery: NEVER count anti-default cash block as a broker rejection / bot cooldown!
                return {
                    "event": "buy_blocked_insufficient_cash",
                    "block_code": exc.block_code,
                    "symbol": bot.symbol,
                    "reason": str(exc),
                }
            return {"event": "blocked_kill_switch", "reason": str(exc)}
        if initial := self._initial_bot_outcome(order, res):
            return initial
        now_after = utc_now_iso()
        broker_id = (res.broker_order_id or "").strip()
        is_ambiguous = res.status == "unknown" or (
            res.status in ("submitted", "filled") and not broker_id
        )

        with self.db.atomic():
            bot = self.db.get_bot(bot.id) or bot
            tranche = (
                next((t for t in bot.tranches if t.index == tranche.index), tranche)
                if tranche is not None
                else None
            )
            order.updated_at = now_after
            order.note = f"{note} | {res.message}"

            if is_ambiguous:
                order.status = "unknown"
                order.broker_order_id = broker_id
                self.db.save_order(order)
                if tranche is not None:
                    tranche.status = "unknown"
                    tranche.staged_order_id = order.id
                    self.db.save_bot(bot)
                ev_u = {
                    "event": "order_unknown",
                    "order": order.model_dump(),
                    "reason": res.message or "下單結果不明，已鎖定批次待券商對帳確認",
                }
                self._emit("order_unknown", ev_u)
                self._push_notifications([ev_u])
                return ev_u

            if res.status == "rejected":
                order.status = "rejected"
                order.reject_category = classify_rejection(res.message or "", getattr(res, "error_code", ""))
                order.broker_order_id = broker_id or f"REJ-{uuid.uuid4().hex[:6]}"
                self.db.save_order(order)
                if tranche is not None:
                    # P0-2: Never unlock tranche if another sibling leg order is still open!
                    open_sibs = self._open_buy_orders_for_tranche(
                        bot.id, tranche.index, bot.cycle_count, exclude_order_id=order.id
                    )
                    if open_sibs:
                        any_unk = any(s.status in ("unknown", "needs_review") for s in open_sibs)
                        tranche.status = "unknown" if any_unk else "submitted"
                        tranche.staged_order_id = open_sibs[0].broker_order_id or open_sibs[0].id
                    else:
                        tranche.status = "waiting"
                        tranche.staged_order_id = None
                        tranche.staged_at = None
                rej_cat = classify_rejection(res.message or "", getattr(res, "error_code", ""))
                self._record_bot_rejection(bot, res.message or "券商拒單", side="BUY", category=rej_cat)
                self.db.save_bot(bot)
                ev_r = {
                    "event": "order_rejected", "order": order.model_dump(), "message": res.message,
                    "reject_category": rej_cat,
                }
                self._emit("order_rejected", ev_r)
                if self._should_push_rejection(bot.id, "BUY", rej_cat):
                    self._push_notifications([ev_r])
                return ev_r

            if res.status == "submitted":
                # P0-1: Do NOT clear consecutive_rejects merely on `submitted` (exchange may reject asynchronously!)
                order.broker_order_id = broker_id
                order.status = "submitted"
                self.db.save_order(order)
                if tranche is not None:
                    tranche.status = "submitted"
                    tranche.staged_order_id = order.broker_order_id
                    tranche.staged_at = now_after
                self.db.save_bot(bot)
                self._emit("order_submitted", {"order": order.model_dump(), "bot": bot.model_dump()})
                return {"event": "order_submitted", "order": order.model_dump(), "bot": bot.model_dump()}

            # Synchronous full fill (Paper marketable order) — single atomic tx!
            fill_p = res.fill_price or limit_price
            exact_fees = self._calc_fees(
                "BUY",
                quantity,
                fill_p,
                exclude_order_id=order.id,
                symbol=bot.symbol,
                order_type="LMT",
                tif=eff_tif,
                actual_order_lot=tw_lot_b,
            )
            order.broker_order_id = broker_id
            order.status = "filled"
            order.filled_quantity = quantity
            order.cum_filled_value_usd = ledger_number(fill_p, quantity, 1, 4)
            order.fill_price = fill_p
            order.notional_usd = exact_fees.gross_order_value_usd
            order.fee_usd = exact_fees.total_fees_usd
            order.booked_fee_usd = exact_fees.total_fees_usd
            self.db.save_order(order)
            self.db.require_new_order_fill(
                order_id=order.id,
                broker_order_id=order.broker_order_id,
                symbol=order.symbol,
                action="BUY",
                delta_qty=quantity,
                cum_filled_qty=quantity,
                fill_price=fill_p,
                notional_usd=exact_fees.gross_order_value_usd,
                fee_usd=exact_fees.total_fees_usd,
                created_at=now_after,
                time_verified=False,
            )
            return self._apply_buy_fill(
                bot,
                tranche,
                quantity,
                fill_p,
                order,
                is_complete=True,
                delta_gross_usd=exact_fees.gross_order_value_usd,
                delta_fee_usd=exact_fees.total_fees_usd,
            )

    def _execute_buy_all_legs(
        self,
        bot: BotConfig,
        tranche,
        quantity: int,
        limit_price: float,
        note: str,
        comp_id: Optional[str] = None,
        idempotency_key: Optional[str] = None,
        *,
        exclude_comp_ids: Optional[set[str]] = None,
        resting: bool = False,
        allow_odd: bool = True,
    ) -> dict[str, Any]:
        """Wave 2 (A10): send the WHOLE quantity now — Taiwan whole lots `(q // 1000) * 1000` + odd remainder
        `q % 1000` in one go — from 08:30 too (TWSE accepts intraday odd-lot orders from 08:30 since 2026/12/07).
        `allow_odd=False` (whole lots only) is kept solely as an explicit caller opt-out.
        Stops at the first leg that is not clearly accepted; returns the first leg's result (or the ambiguous one,
        so callers never treat an unknown leg as clean)."""
        legs = self._tw_legs(int(quantity), allow_odd=allow_odd) if self.market == "TW" else [int(quantity)]
        if not legs:
            return {}
        leg_events: list[dict[str, Any]] = []
        first: Optional[dict[str, Any]] = None
        last: dict[str, Any] = {}
        for leg_no, leg_qty in enumerate(legs):
            if leg_no == 0:
                cur_bot, cur_tr = bot, tranche
            else:
                cur_bot = self.db.get_bot(bot.id)
                if cur_bot is None or cur_bot.is_paused:
                    break
                cur_tr = (
                    next((t for t in cur_bot.tranches if t.index == tranche.index), None)
                    if tranche is not None
                    else None
                )
                if tranche is not None and cur_tr is None:
                    break
            last = self._execute_buy(
                cur_bot,
                cur_tr,
                leg_qty,
                limit_price,
                note if leg_no == 0 else f"{note}（整股＋零股一次送齊 {leg_no + 1}/{len(legs)}）",
                comp_id=comp_id,
                idempotency_key=(
                    idempotency_key if leg_no == 0 else (f"{idempotency_key}|twleg|{leg_no}" if idempotency_key else None)
                ),
                exclude_comp_ids=exclude_comp_ids,
                resting=resting,
            )
            leg_events.append(last)
            if first is None:
                first = last
            if last.get("event") not in ("order_submitted", "order_filled", "order_partial_filled"):
                break
        result = last if (spot_receipt.uncertain_leg(last) or last.get("event") == "order_cancelled") else (first or last)
        if len(legs) == 1 and self.market != "TW":
            return result
        return {**result, "split_results": leg_events}

    def _execute_sell_all_legs(
        self,
        bot: BotConfig,
        tier,
        quantity: int,
        limit_price: float,
        note: str,
        quote: Optional[Quote],
        comp_id: Optional[str] = None,
        idempotency_key: Optional[str] = None,
        *,
        resting: bool = False,
        allow_odd: bool = True,
        price_floor: Optional[float] = None,
    ) -> dict[str, Any]:
        """Wave 2 (A10): SELL counterpart of `_execute_buy_all_legs` (whole lots + odd remainder together)."""
        q = quote if quote is not None else self.broker.get_quote(bot.symbol)
        legs = self._tw_legs(int(quantity), allow_odd=allow_odd) if self.market == "TW" else [int(quantity)]
        if not legs:
            return {}
        leg_events: list[dict[str, Any]] = []
        first: Optional[dict[str, Any]] = None
        last: dict[str, Any] = {}
        for leg_no, leg_qty in enumerate(legs):
            if leg_no == 0:
                cur_bot, cur_tier = bot, tier
            else:
                cur_bot = self.db.get_bot(bot.id)
                if cur_bot is None or cur_bot.total_shares <= 0:
                    break
                cur_tier = next((t for t in cur_bot.tp_tiers if t.tier == tier.tier), None) if tier is not None else None
                if tier is not None and cur_tier is None:
                    break
            last = self._execute_sell(
                cur_bot,
                cur_tier,
                leg_qty,
                limit_price,
                note if leg_no == 0 else f"{note}（整股＋零股一次送齊 {leg_no + 1}/{len(legs)}）",
                q,
                comp_id=comp_id,
                idempotency_key=(
                    idempotency_key if leg_no == 0 else (f"{idempotency_key}|twleg|{leg_no}" if idempotency_key else None)
                ),
                resting=resting,
                price_floor=price_floor,
            )
            leg_events.append(last)
            if first is None:
                first = last
            if last.get("event") not in ("order_submitted", "order_filled", "order_partial_filled"):
                break
        result = last if (spot_receipt.uncertain_leg(last) or last.get("event") == "order_cancelled") else (first or last)
        if len(legs) == 1 and self.market != "TW":
            return result
        return {**result, "split_results": leg_events}

    def _execute_sell(
        self,
        bot: BotConfig,
        tier,
        quantity: int,
        limit_price: float,
        note: str,
        quote: Quote,
        comp_id: Optional[str] = None,
        reprice_attempts: int = 0,
        idempotency_key: Optional[str] = None,
        *,
        resting: bool = False,
        deferred_plan: Optional[dict] = None,
        price_floor: Optional[float] = None,
    ) -> dict[str, Any]:
        # P0-1 / P1-2: Check caller deadline & hard in-memory + DB kill-switch choke point before ANY order submission!
        check_mutation_cancelled("_execute_sell")
        if self.is_kill_switch_active():
            return {"event": "blocked_kill_switch", "reason": "帳號急停（Kill Switch）已啟動，已中止送出賣單"}
        # P0-7 & P1-5: Verify broker/DB alignment and broker health BEFORE submitting!
        unhealthy_ev = self._check_broker_healthy_for_order()
        if unhealthy_ev is not None:
            return unhealthy_ev

        # P0-5: Strictly cap SELL quantity by FREE sellable shares (total_shares - in-flight SELL orders)!
        free_sell = self._get_free_bot_sell_shares(bot, exclude_comp_id=comp_id)
        limit_price = self._round_market_price(
            limit_price, bot.symbol, "down", clamp_limits=True, clamp_action="SELL"
        )
        if price_floor is not None and price_floor > 0:
            limit_price = max(limit_price, float(price_floor))
        is_trailing_sell = bool(tier is not None and tier.tier == 3)
        qty = self._first_optimal_leg_qty(
            "SELL",
            min(quantity, free_sell),
            limit_price,
            bot.symbol,
            prefer_fast_exit=is_trailing_sell,
        )
        if qty <= 0:
            return {
                "event": "order_rejected",
                "message": (
                    "目前無可賣出持倉股數（今日買進股數依 T+1 規定次一交易日 08:30 起才可賣出，或已全數在途委託賣出中）"
                    if self.market == "TW"
                    else "目前無可賣出持倉股數（或已全數在途委託賣出中）"
                ),
            }
        if self.market == "TW" and qty < 1000 and not resting:
            limit_price = self._tw_odd_lot_adjusted_limit("SELL", qty, bot.symbol, limit_price, float(quote.price or 0))
            if price_floor is not None and price_floor > 0:
                limit_price = max(limit_price, float(price_floor))
        # Wave 2 (A4): disposition stock needing prepayment -> reserve stock (圈券) BEFORE the sell order
        if self.market == "TW":
            disp_ok, disp_msg = self._ensure_disposition_sell_reserve(bot.symbol, qty)
            if not disp_ok:
                self._record_bot_rejection(bot, f"處置股預收券失敗：{disp_msg}", side="SELL", category="disposition_prepay_required")
                self.db.save_bot(bot)
                ev_d = {
                    "event": "disposition_reserve_failed",
                    "bot_id": bot.id,
                    "symbol": bot.symbol,
                    "quantity": qty,
                    "reason": f"{bot.symbol} 處置股賣出前預收券（reserve_stock）失敗，未送出賣單，稍後自動重試：{disp_msg}",
                }
                self._emit_disposition_event(f"reserve:{bot.id}", ev_d)
                return ev_d

        now = utc_now_iso()
        session = self.get_market_session()
        eff_tif = self._default_tif()
        tw_lot_s: Optional[Literal["Common", "IntradayOdd"]] = (
            ("IntradayOdd" if qty < 1000 else "Common") if self.market == "TW" else None
        )
        est_fees = self._calc_fees(
            "SELL",
            qty,
            limit_price,
            symbol=bot.symbol,
            order_type="LMT",
            tif=eff_tif,
            actual_order_lot=tw_lot_s,
        )
        order = OrderRecord(
            id=f"ord-{uuid.uuid4().hex[:8]}",
            broker_order_id="",
            broker_type=self.broker.broker_type,
            bot_id=bot.id,
            bot_name=bot.name,
            leg_type="tp_tier" if tier is not None else "manual_bot",
            leg_index=tier.tier if tier is not None else 0,
            cycle_count=bot.cycle_count,
            comp_id=comp_id,
            idempotency_key=idempotency_key,
            symbol=bot.symbol,
            action="SELL",
            order_type="LMT",
            tif=eff_tif,
            quantity=qty,
            filled_quantity=0,
            cum_filled_value_usd=0.0,
            booked_fee_usd=0.0,
            limit_price=limit_price,
            fill_price=None,
            notional_usd=est_fees.gross_order_value_usd,
            fee_usd=est_fees.total_fees_usd,
            status="pending_submit",
            submitted_et_date=session.et_date_str,
            effective_et_date=self._effective_order_date_for_session(session),
            reprice_attempts=reprice_attempts,
            last_reprice_at=now if reprice_attempts > 0 else None,
            note=note,
            created_at=now,
            updated_at=now,
        )
        # P0-2 / P1-3 / P1-5: Persist intent & lock tier BEFORE calling _submit_order (final kill gate)!
        if self.is_kill_switch_active():
            return {"event": "blocked_kill_switch", "reason": "緊急急停啟動中，禁止賣出"}
        with self.db.atomic():
            self.db.save_order(order)
            if deferred_plan:
                # A draft consumes its own shares, never the accepted sibling's T+1 reservation.
                self._store_deferred_sale(bot, order, deferred_plan)
            if tier is not None:
                tier.status = "exiting" if (tier.tier == 3 and tier.exit_active) else "submitted"
                tier.staged_order_id = order.id
                tier.staged_at = now
                self.db.save_bot(bot)

        try:
            res = self._submit_order(
                BrokerOrderRequest(
                    symbol=bot.symbol,
                    action="SELL",
                    quantity=qty,
                    limit_price=limit_price,
                    order_type="LMT",
                    tif=eff_tif,
                ),
                order_id=order.id,
                exclude_comp_id=comp_id,
            )
            evidence.record_placement(self.db, order, res)
        except (_KillSwitchBlockedOrder, MutationCancelledError) as exc:
            self._rollback_unsent_order(
                order.id,
                bot_id=bot.id if tier is not None else None,
                leg_type="tp_tier" if tier is not None else None,
                leg_index=tier.tier if tier is not None else None,
            )
            if isinstance(exc, MutationCancelledError):
                raise
            return {"event": "blocked_kill_switch", "reason": str(exc)}
        if initial := self._initial_bot_outcome(order, res):
            return initial
        now_after = utc_now_iso()
        broker_id = (res.broker_order_id or "").strip()
        is_ambiguous = res.status == "unknown" or (
            res.status in ("submitted", "filled") and not broker_id
        )

        with self.db.atomic():
            bot = self.db.get_bot(bot.id) or bot
            tier = (
                next((t for t in bot.tp_tiers if t.tier == tier.tier), tier)
                if tier is not None
                else None
            )
            order.updated_at = now_after
            order.note = f"{note} | {res.message}"

            if is_ambiguous:
                order.status = "unknown"
                order.broker_order_id = broker_id
                self.db.save_order(order)
                if tier is not None:
                    tier.status = "unknown"
                    tier.staged_order_id = order.id
                    self.db.save_bot(bot)
                ev_u = {
                    "event": "order_unknown",
                    "order": order.model_dump(),
                    "reason": res.message or "賣單結果不明，已鎖定階層待券商對帳確認",
                }
                self._emit("order_unknown", ev_u)
                self._push_notifications([ev_u])
                return ev_u

            if res.status == "rejected":
                order.status = "rejected"
                order.reject_category = classify_rejection(res.message or "", getattr(res, "error_code", ""))
                order.broker_order_id = broker_id or f"REJ-{uuid.uuid4().hex[:6]}"
                self.db.save_order(order)
                self.db.delete_kv("deferred_t1_plan:" + order.id)
                if tier is not None:
                    tier.status = self._idle_tier_status(bot, tier, exclude_order_id=order.id)  # type: ignore[assignment]
                    if tier.status in ("waiting", "armed", "exiting", "filled"):
                        tier.staged_order_id = None
                        tier.staged_at = None
                rej_cat = classify_rejection(res.message or "", getattr(res, "error_code", ""))
                self._record_bot_rejection(bot, res.message or "券商拒單", side="SELL", category=rej_cat)
                self.db.save_bot(bot)
                ev_r = {
                    "event": "order_rejected", "order": order.model_dump(), "message": res.message,
                    "reject_category": rej_cat,
                }
                self._emit("order_rejected", ev_r)
                if self._should_push_rejection(bot.id, "SELL", rej_cat):
                    self._push_notifications([ev_r])
                return ev_r

            if res.status == "submitted":
                # P0-1: Do NOT clear consecutive_rejects merely on `submitted`!
                order.broker_order_id = broker_id
                order.status = "submitted"
                self.db.save_order(order)
                if tier is not None:
                    tier.status = "exiting" if (tier.tier == 3 and tier.exit_active) else "submitted"
                    tier.staged_order_id = order.broker_order_id
                    tier.staged_at = now_after
                    if tier.tier == 3:
                        tier.reprice_et_date = session.et_date_str
                self.db.save_bot(bot)
                self._emit("order_submitted", {"order": order.model_dump(), "bot": bot.model_dump()})
                return {"event": "order_submitted", "order": order.model_dump(), "bot": bot.model_dump()}

            fill_p = res.fill_price or limit_price
            exact_fees = self._calc_fees(
                "SELL",
                qty,
                fill_p,
                exclude_order_id=order.id,
                symbol=bot.symbol,
                order_type="LMT",
                tif=eff_tif,
                actual_order_lot=tw_lot_s,
            )
            order.broker_order_id = broker_id
            order.status = "filled"
            order.filled_quantity = qty
            order.cum_filled_value_usd = ledger_number(fill_p, qty, 1, 4)
            order.fill_price = fill_p
            order.notional_usd = exact_fees.gross_order_value_usd
            order.fee_usd = exact_fees.total_fees_usd
            order.booked_fee_usd = exact_fees.total_fees_usd
            self.db.save_order(order)
            self.db.require_new_order_fill(
                order_id=order.id,
                broker_order_id=order.broker_order_id,
                symbol=order.symbol,
                action="SELL",
                delta_qty=qty,
                cum_filled_qty=qty,
                fill_price=fill_p,
                notional_usd=exact_fees.gross_order_value_usd,
                fee_usd=exact_fees.total_fees_usd,
                created_at=now_after,
                time_verified=False,
            )
            sell_ev = self._apply_sell_fill(
                bot,
                tier,
                qty,
                fill_p,
                order,
                quote,
                is_complete=True,
                delta_gross_usd=exact_fees.gross_order_value_usd,
                delta_fee_usd=exact_fees.total_fees_usd,
            )
        # P1-12: If synchronous sell triggered cycle reset, cancel any lingering old-cycle open orders outside atomic tx!
        reset_bid = sell_ev.pop("_cycle_reset_bot_id", None)
        prev_cyc = sell_ev.pop("_prev_cycle_count", None)
        if reset_bid and prev_cyc is not None:
            self._cancel_old_cycle_open_orders(reset_bid, prev_cyc)
        return sell_ev

    def evaluate_bot(
        self, bot: BotConfig, now_ts: Optional[float] = None
    ) -> list[dict[str, Any]]:
        """Evaluate a single bot against latest price tick."""
        with self._engine_lock:
            self._flush_unsent_rollbacks()
            events: list[dict[str, Any]] = []
            bot = self.db.get_bot(bot.id) or bot
            # P1-2 & R3 P3-2: Respect independent is_paused flag strictly AND clear untradable timer so
            # pausing/resuming never inflates continuous untradable duration!
            # Wave 1 (4): an `auto_reject_cooldown` bot that holds shares keeps its protective exits (exit-only).
            exit_only = False
            if bot.is_paused or bot.status == "paused":
                if not (self._is_exit_only_cooldown(bot) and bot.total_shares > 0 and not bot.custom_etf_id):
                    self._untradable_rth_since.pop(bot.id, None)
                    return events
                exit_only = True

            settings = self.db.get_settings()
            if self._emergency_kill_latch and not settings.kill_switch:
                settings = settings.model_copy(update={"kill_switch": True})
            if bot.custom_etf_id:
                return self._evaluate_etf_bot(bot, settings, now_ts)
            session = self.get_market_session()
            if self.market == "TW":
                # Wave 2 (A5): Taiwan keeps real ROD limits resting at every valid buy / TP1 / TP2 price from 08:30.
                # Needs only today's contract band (no live print), so it runs before the quote gate.
                events.extend(self._place_tw_resting_orders(bot, session, exit_only=exit_only))
                bot = self.db.get_bot(bot.id) or bot
            quote = self.broker.get_quote(bot.symbol)
            strict_ok = self._is_quote_tradable(quote, require_rth_ready=session.is_rth)
            if not strict_ok and bot.total_shares > 0 and self._is_quote_exit_tradable(quote, session):
                # Wave 1 (5): stream alive + today's contract -> exits keep working, new buys stay blocked
                strict_ok = True
                exit_only = True
            if not strict_ok:
                # P3-1 / R3 P3-2: Alert if a held symbol stays untradable for >= 5 minutes during RTH
                # so trailing stops / take-profits can never go silently blind!
                if session.is_rth and bot.total_shares > 0:
                    now_m = time.monotonic()
                    since_m = self._untradable_rth_since.setdefault(bot.id, now_m)
                    last_a = self._untradable_rth_last_alert.get(bot.id)
                    if (now_m - since_m) >= 300.0 and (last_a is None or (now_m - last_a) >= 900.0):
                        self._untradable_rth_last_alert[bot.id] = now_m
                        mins = max(int((now_m - since_m) // 60), 5)
                        if quote.is_halted:
                            why = "標的暫停交易"
                        elif not quote.rth_session_ready:
                            why = f"尚未收到今日{'盤中' if self.market == 'TW' else '正規盤'}有效開盤報價"
                        elif quote.is_stale:
                            why = "即時報價已逾時"
                        else:
                            why = "目前無法確認即時行情的來源或時間"
                        alert_ev = {
                            "event": "quote_untradable_alert",
                            "bot_id": bot.id,
                            "bot_name": bot.name,
                            "symbol": bot.symbol,
                            "held_shares": bot.total_shares,
                            "untradable_minutes": mins,
                            "reason": (
                                f"持股機器人 {bot.name}（{bot.symbol}，持倉 {bot.total_shares} 股）"
                                + (
                                    # TW take-profits already rest at the exchange as ROD; only the trailing stop is blind
                                    f"於盤中已連續 {mins} 分鐘無法取得可交易報價（{why}），"
                                    "期間移動停利暫停觸發，已掛出的當日停利限價單仍有效。"
                                    if self.market == "TW"
                                    else f"於正規盤已連續 {mins} 分鐘無法取得可交易報價（{why}），"
                                    "期間移動停利與自動出場暫停觸發。"
                                )
                                + "取得有效報價後會自動恢復監控。如需立即出場，請先到券商核對持股及掛單再決定是否賣出。"
                            ),
                        }
                        events.append(alert_ev)
                        self._emit("quote_untradable_alert", alert_ev)
                        self._push_notifications([alert_ev])
                else:
                    self._untradable_rth_since.pop(bot.id, None)
                return events
            self._untradable_rth_since.pop(bot.id, None)
            use_ext = bool(
                not quote.is_override
                and not session.is_rth
                and quote.extended_price
                and quote.extended_price > 0
            )
            eval_price = quote.extended_price if use_ext else quote.price
            _ = now_ts

            # Wave 2 (A5): the velocity brake was removed — a fast drop still buys, a fast spike still takes profit.
            # Red-team P1-1: never buy while Tier 3 is liquidating the position (`exiting`)
            block_buy = bool(bot.buy_paused or exit_only or self._bot_exit_active(bot))
            if bot.buy_paused:
                events.extend(
                    self._withdraw_bot_staged_orders(bot, "已停止加碼（只賣不買），撤銷預掛買單", side="BUY")
                )
                bot = self.db.get_bot(bot.id) or bot

            fee_rate = self._effective_buy_fee_rate(settings)
            bot_changed = False

            # 1) When flat in swing_high mode, keep reference_high moving up with new highs
            if bot.total_shares == 0 and bot.anchor_mode == "swing_high" and eval_price > bot.reference_high:
                bot.reference_high = round(eval_price, 2)
                recalc = compute_tranche_plan(
                    budget_usd=bot.budget_usd,
                    tranche_weights=bot.tranche_weights,
                    buy_drops_pct=bot.buy_drops_pct,
                    anchor_mode=bot.anchor_mode,
                    reference_high=bot.reference_high,
                    current_price=eval_price,
                    fee_rate=fee_rate,
                    market=self.market,
                    symbol=bot.symbol,
                )
                for i, new_t in enumerate(recalc):
                    if i < len(bot.tranches) and bot.tranches[i].status == "waiting":
                        bot.tranches[i].trigger_price = new_t.trigger_price
                        bot.tranches[i].planned_shares = new_t.planned_shares
                bot_changed = True

            # 2) Track trailing high while holding shares
            if bot.total_shares > 0 and eval_price > bot.trailing_high_price:
                bot.trailing_high_price = round(eval_price, 2)
                if bot.strategy_type == "wide_grid" and len(bot.tp_tiers) >= 3:
                    bot.tp_tiers[2].target_price = round(
                        bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2
                    )
                bot_changed = True

            if bot_changed:
                self.db.save_bot(bot)

            # 3) US: software touch-price buys (+ proximity staging). TW buys rest as real ROD orders (pass above).
            stage_pct = max(float(settings.proximity_stage_pct), 0.0)
            withdraw_pct = max(float(settings.proximity_withdraw_pct), stage_pct + 0.5)
            rth_ready = not self._must_queue_for_rth(session)
            in_backoff = self._bot_in_reject_backoff(bot)

            for idx, tr in enumerate(bot.tranches):
                if block_buy or self.market == "TW":
                    break
                if tr.status not in ("waiting", "staged") or tr.planned_shares <= 0:
                    continue
                t1_locked = bot.tranches[0].status == "filled" or (
                    bot.tranches[0].filled_shares > 0 and bool(bot.t1_anchor_price)
                )
                if bot.anchor_mode == "deep_dip" and idx > 0 and not t1_locked:
                    break

                dist_pct = (
                    round(((eval_price - tr.trigger_price) / tr.trigger_price) * 100.0, 2)
                    if tr.trigger_price > 0
                    else 999.0
                )

                if tr.status == "staged":
                    is_live_broker_order = bool(
                        tr.staged_order_id and not tr.staged_order_id.startswith("STG-")
                    )
                    if eval_price <= tr.trigger_price:
                        if is_live_broker_order:
                            events.extend(self.sync_broker_orders())
                            break
                        tr.staged_order_id = None
                        tr.staged_at = None
                        tr.status = "waiting"
                        self.db.save_bot(bot)
                        reason = (
                            f"預掛第 {tr.index} 批買點 {self._cur()}{tr.trigger_price:.2f} 觸價成交（現價 {self._cur()}{eval_price:.2f}）"
                        )
                        ev = self._handle_buy_trigger(bot, tr, quote, reason)
                        if ev:
                            events.append(ev)
                        break
                    elif dist_pct > withdraw_pct or self.is_kill_switch_active() or not rth_ready:
                        ok, sync_evs = self._cancel_staged_order_safe(
                            tr.staged_order_id, "股價拉遠自動撤銷預掛單"
                        )
                        events.extend(sync_evs)
                        bot = self.db.get_bot(bot.id) or bot
                        tr = next((x for x in bot.tranches if x.index == tr.index), tr)
                        if not ok or tr.status == "filled":
                            break
                        tr.status = (
                            "filled"
                            if (tr.filled_shares >= tr.planned_shares and tr.planned_shares > 0)
                            else "waiting"
                        )
                        tr.staged_order_id = None
                        tr.staged_at = None
                        self.db.save_bot(bot)
                        w_reason = (
                            f"股價反彈拉遠 +{dist_pct:.2f}%（逾 +{withdraw_pct:g}%），已自動撤銷第 {tr.index} 批預掛買單並釋放圈存資金"
                            if dist_pct > withdraw_pct
                            else f"非正規盤或急停啟動，自動撤銷第 {tr.index} 批預掛買單並釋放圈存資金"
                        )
                        ev = {
                            "event": "order_withdrawn",
                            "bot_id": bot.id,
                            "bot_name": bot.name,
                            "symbol": bot.symbol,
                            "action": "BUY",
                            "leg": f"B{tr.index}",
                            "price": tr.trigger_price,
                            "reason": w_reason,
                        }
                        events.append(ev)
                        self._emit("order_withdrawn", ev)
                    break

                if in_backoff or self._is_leg_on_user_hold(tr, session):
                    break

                # tr.status == "waiting"
                if tr.immediate_cap_pct and tr.status == "waiting":
                    # Wave 2 (A1): 立即進場第 1 批 keeps re-placing every trading day at its daily cap (never given up)
                    if rth_ready and self._remaining_tranche_shares(bot, tr) > 0:
                        ev = self._handle_buy_trigger(
                            bot, tr, quote, f"立即進場第 {tr.index} 批（當日上限＝參考價 +{tr.immediate_cap_pct:g}%）"
                        )
                        if ev:
                            events.append(ev)
                    break
                if eval_price <= tr.trigger_price:
                    reason = (
                        f"觸及第 {tr.index} 批倒金字塔買點 {self._cur()}{tr.trigger_price:.2f}（現價 {self._cur()}{eval_price:.2f}）"
                    )
                    ev = self._handle_buy_trigger(bot, tr, quote, reason)
                    if ev:
                        events.append(ev)
                    break

                if (
                    stage_pct > 0
                    and 0 < dist_pct <= stage_pct
                    and not self.is_kill_switch_active()
                    and rth_ready
                    and not self.db.has_queued_compensation_for_leg(bot.id, "BUY", "tranche", tr.index)
                ):
                    # Round 2 P1-A: NEVER clamp staged BUY across daily limits; skip staging if trigger is outside today's band!
                    stage_buy_price = self._round_market_price(
                        tr.trigger_price, bot.symbol, "down", clamp_limits=False
                    )
                    if self.market == "TW":
                        ld_sb, lu_sb = self._get_tw_price_limits(bot.symbol)
                        if (ld_sb and ld_sb > 0 and stage_buy_price < ld_sb - 1e-6) or (
                            lu_sb and lu_sb > 0 and stage_buy_price > lu_sb + 1e-6
                        ):
                            break
                    rem_tr_total = self._remaining_tranche_shares(bot, tr)
                    rem_stage_qty = self._first_optimal_leg_qty(
                        "BUY", rem_tr_total, stage_buy_price, bot.symbol
                    )
                    if rem_stage_qty <= 0:
                        break
                    _, _, other_open_buy_gross = self._get_buy_reservations(
                        exclude_staged_bot_leg=(bot.id, tr.index)
                    )
                    stage_tif = self._default_tif()
                    fees = self._calc_fees(
                        "BUY",
                        rem_stage_qty,
                        stage_buy_price,
                        extra_monthly_vol_usd=other_open_buy_gross,
                        symbol=bot.symbol,
                        order_type="LMT",
                        tif=stage_tif,
                        actual_order_lot=(
                            ("IntradayOdd" if rem_stage_qty < 1000 else "Common")
                            if self.market == "TW"
                            else None
                        ),
                    )
                    stage_gate = self._evaluate_buy_cash_gate(
                        fees.buy_cash_reserve_net,
                        candidate_gross_usd=fees.gross_order_value_usd,
                        exclude_staged_bot_leg=(bot.id, tr.index),
                        symbol=bot.symbol,
                        notify_on_block=True,
                    )
                    if stage_gate["allowed"]:
                        now_stg = utc_now_iso()
                        if self._is_paper_broker():
                            staged_id = f"STG-{uuid.uuid4().hex[:8].upper()}"
                            tr.status = "staged"
                            tr.staged_order_id = staged_id
                            tr.staged_at = now_stg
                            self.db.save_bot(bot)
                        else:
                            # P0-7 / P1-5: Verify broker health & DB match BEFORE placing staged BUY!
                            unhealthy_ev = self._check_broker_healthy_for_order()
                            if unhealthy_ev is not None:
                                break
                            # Persist intent BEFORE calling broker.place_order (P0-2 / P1-5)
                            stg_ord = OrderRecord(
                                id=f"ord-{uuid.uuid4().hex[:8]}",
                                broker_order_id="",
                                broker_type=self.broker.broker_type,
                                bot_id=bot.id,
                                bot_name=bot.name,
                                leg_type="tranche",
                                leg_index=tr.index,
                                cycle_count=bot.cycle_count,
                                symbol=bot.symbol,
                                action="BUY",
                                order_type="LMT",
                                tif=stage_tif,
                                quantity=rem_stage_qty,
                                filled_quantity=0,
                                cum_filled_value_usd=0.0,
                                booked_fee_usd=0.0,
                                limit_price=stage_buy_price,
                                fill_price=None,
                                notional_usd=fees.gross_order_value_usd,
                                fee_usd=fees.total_fees_usd,
                                status="pending_submit",
                                submitted_et_date=session.et_date_str,
                                effective_et_date=self._effective_order_date_for_session(session),
                                note=f"逼近預掛第 {tr.index} 批買單",
                                created_at=now_stg,
                                updated_at=now_stg,
                            )
                            with self.db.atomic():
                                self.db.save_order(stg_ord)
                                tr.status = "staged"
                                tr.staged_order_id = stg_ord.id
                                tr.staged_at = now_stg
                                self.db.save_bot(bot)

                            try:
                                res = self._submit_order(
                                    BrokerOrderRequest(
                                        symbol=bot.symbol,
                                        action="BUY",
                                        quantity=rem_stage_qty,
                                        limit_price=stage_buy_price,
                                        order_type="LMT",
                                        tif=stage_tif,
                                    ),
                                    order_id=stg_ord.id,
                                    exclude_staged_bot_leg=(bot.id, tr.index),
                                )
                                evidence.record_placement(self.db, stg_ord, res)
                            except (_KillSwitchBlockedOrder, _InsufficientFundsBlockedOrder, MutationCancelledError) as exc:
                                self._rollback_unsent_order(
                                    stg_ord.id,
                                    bot_id=bot.id,
                                    leg_type="tranche",
                                    leg_index=tr.index,
                                )
                                if isinstance(exc, MutationCancelledError):
                                    raise
                                break
                            bid = (res.broker_order_id or "").strip()
                            is_ambig = res.status == "unknown" or (
                                res.status in ("submitted", "filled") and not bid
                            )
                            now_a = utc_now_iso()
                            with self.db.atomic():
                                bot = self.db.get_bot(bot.id) or bot
                                tr = next((x for x in bot.tranches if x.index == tr.index), tr)
                                stg_ord.updated_at = now_a
                                stg_ord.note = f"逼近預掛第 {tr.index} 批買單 | {res.message}"
                                if is_ambig:
                                    stg_ord.status = "unknown"
                                    stg_ord.broker_order_id = bid
                                    self.db.save_order(stg_ord)
                                    tr.status = "unknown"
                                    tr.staged_order_id = stg_ord.id
                                    self.db.save_bot(bot)
                                    ev_u = {
                                        "event": "order_unknown",
                                        "order": stg_ord.model_dump(),
                                        "reason": res.message or "預掛買單回應不明，已鎖定待對帳",
                                    }
                                    events.append(ev_u)
                                    self._emit("order_unknown", ev_u)
                                    break
                                if res.status == "rejected":
                                    stg_ord.status = "rejected"
                                    stg_ord.broker_order_id = bid or f"REJ-{uuid.uuid4().hex[:6]}"
                                    self.db.save_order(stg_ord)
                                    tr.status = "waiting"
                                    tr.staged_order_id = None
                                    tr.staged_at = None
                                    self._record_bot_rejection(
                                        bot, res.message or "預掛買單遭拒", side="BUY",
                                        error_code=getattr(res, "error_code", ""),
                                    )
                                    self.db.save_bot(bot)
                                    ev_r = {"event": "order_rejected", "order": stg_ord.model_dump(), "message": res.message}
                                    events.append(ev_r)
                                    self._emit("order_rejected", ev_r)
                                    self._push_notifications([ev_r])
                                    break
                                stg_ord.broker_order_id = bid
                                if res.status == "filled":
                                    fill_p_s = res.fill_price or tr.trigger_price
                                    ef = self._calc_fees(
                                        "BUY", rem_stage_qty, fill_p_s, exclude_order_id=stg_ord.id, symbol=bot.symbol
                                    )
                                    stg_ord.status = "filled"
                                    stg_ord.filled_quantity = rem_stage_qty
                                    stg_ord.cum_filled_value_usd = ledger_number(fill_p_s, rem_stage_qty, 1, 4)
                                    stg_ord.fill_price = fill_p_s
                                    stg_ord.notional_usd = ef.gross_order_value_usd
                                    stg_ord.fee_usd = ef.total_fees_usd
                                    stg_ord.booked_fee_usd = ef.total_fees_usd
                                    self.db.save_order(stg_ord)
                                    self.db.require_new_order_fill(
                                        stg_ord.id, bid, bot.symbol, "BUY", rem_stage_qty,
                                        rem_stage_qty, fill_p_s, ef.gross_order_value_usd, ef.total_fees_usd, now_a,
                                        time_verified=False,
                                    )
                                    ev_f = self._apply_buy_fill(
                                        bot, tr, rem_stage_qty, fill_p_s, stg_ord, is_complete=True,
                                        delta_gross_usd=ef.gross_order_value_usd, delta_fee_usd=ef.total_fees_usd,
                                    )
                                    events.append(ev_f)
                                    break
                                stg_ord.status = "submitted"
                                self.db.save_order(stg_ord)
                                tr.status = "staged"
                                tr.staged_order_id = bid
                                tr.staged_at = now_a
                                self.db.save_bot(bot)

                        ev = {
                            "event": "order_staged",
                            "bot_id": bot.id,
                            "bot_name": bot.name,
                            "symbol": bot.symbol,
                            "action": "BUY",
                            "leg": f"B{tr.index}",
                            "quantity": rem_stage_qty,
                            "price": tr.trigger_price,
                            "distance_pct": dist_pct,
                            "reserved_usd": fees.buy_cash_reserve_net,
                            "reason": f"現價 {self._cur()}{eval_price:.2f} 逼近第 {tr.index} 批買點 {self._cur()}{tr.trigger_price:.2f}（距 +{dist_pct:.2f}% <= {stage_pct:g}%），已自動預掛限價買單",
                        }
                        events.append(ev)
                        self._emit("order_staged", ev)
                    break

            bot = self.db.get_bot(bot.id) or bot
            if (bot.is_paused or bot.status == "paused") and not self._is_exit_only_cooldown(bot):
                return events

            # 4) Evaluate Sell Take-Profit Tiers & Software Trailing Stop (wide_grid only)
            if bot.strategy_type == "wide_grid" and bot.total_shares > 0 and bot.avg_cost > 0 and len(bot.tp_tiers) >= 3:
                t1, t2, t3 = bot.tp_tiers[0], bot.tp_tiers[1], bot.tp_tiers[2]
                profit_pct = ((eval_price - bot.avg_cost) / bot.avg_cost) * 100.0
                # Wave 1 (4): exits consult ONLY their own SELL backoff (never the BUY backoff)
                in_backoff = self._bot_in_sell_reject_backoff(bot)
                # P0-7: 13:25-13:30 closing auction -> no pointless 45s cancel/reprice churn on Tier 3
                in_auction = bool(getattr(session, "is_closing_auction", False))

                def _eval_tp_tier(tier_obj, pct_label: float, tier_desc: str) -> Optional[dict[str, Any]]:
                    nonlocal bot
                    if tier_obj.status not in ("waiting", "staged") or tier_obj.planned_shares <= 0 or not tier_obj.target_price:
                        return None
                    if tier_obj.status == "waiting" and self.db.has_queued_compensation_for_leg(
                        bot.id, "SELL", "tp_tier", tier_obj.tier
                    ):
                        return None
                    dist_sell = round(
                        ((tier_obj.target_price - eval_price) / tier_obj.target_price) * 100.0, 2
                    )
                    if tier_obj.status == "staged":
                        is_live_broker_order = bool(
                            tier_obj.staged_order_id and not tier_obj.staged_order_id.startswith("STG-")
                        )
                        if eval_price >= tier_obj.target_price:
                            if is_live_broker_order:
                                sync_evs = self.sync_broker_orders()
                                return sync_evs[0] if sync_evs else None
                            tier_obj.staged_order_id = None
                            tier_obj.staged_at = None
                            tier_obj.status = "waiting"
                            self.db.save_bot(bot)
                            return self._handle_sell_trigger(
                                bot,
                                tier_obj,
                                quote,
                                f"預掛{tier_desc}達標（+{profit_pct:.1f}% >= +{pct_label:g}%），觸價成交抽水",
                            )
                        if dist_sell > withdraw_pct or self.is_kill_switch_active() or not rth_ready:
                            ok, sync_evs = self._cancel_staged_order_safe(
                                tier_obj.staged_order_id, "股價回落自動撤銷預掛停利單"
                            )
                            bot = self.db.get_bot(bot.id) or bot
                            tier_obj = next((x for x in bot.tp_tiers if x.tier == tier_obj.tier), tier_obj)
                            if not ok or tier_obj.status == "filled":
                                return sync_evs[0] if sync_evs else None
                            tier_obj.status = (
                                "filled"
                                if (tier_obj.filled_shares >= tier_obj.planned_shares and tier_obj.planned_shares > 0)
                                else "waiting"
                            )
                            tier_obj.staged_order_id = None
                            tier_obj.staged_at = None
                            bot.tp_tiers = compute_tp_tiers(
                                total_shares=bot.total_shares,
                                avg_cost=bot.avg_cost,
                                tp1_pct=bot.tp1_pct,
                                tp2_pct=bot.tp2_pct,
                                trailing_stop_pct=bot.trailing_stop_pct,
                                trailing_high_price=bot.trailing_high_price,
                                trailing_armed=bot.trailing_armed,
                                existing_tiers=bot.tp_tiers,
                                market=self.market,
                                symbol=bot.symbol,
                            )
                            self.db.save_bot(bot)
                            ev_w = {
                                "event": "order_withdrawn",
                                "bot_id": bot.id,
                                "bot_name": bot.name,
                                "symbol": bot.symbol,
                                "action": "SELL",
                                "leg": f"TP{tier_obj.tier}",
                                "price": tier_obj.target_price,
                                "reason": f"股價回落拉遠 -{dist_sell:.2f}%（逾 -{withdraw_pct:g}%），已自動撤銷預掛停利單並釋放持倉股數",
                            }
                            self._emit("order_withdrawn", ev_w)
                            return ev_w
                        return None

                    if in_backoff or self._is_leg_on_user_hold(tier_obj, session):
                        return None

                    if eval_price >= tier_obj.target_price:
                        s_reason = f"{tier_desc}達標（+{profit_pct:.1f}% >= +{pct_label:g}%），落袋 1/3 利潤抽水"
                        return self._handle_sell_trigger(
                            bot,
                            tier_obj,
                            quote,
                            s_reason,
                        )

                    if (
                        stage_pct > 0
                        and 0 < dist_sell <= stage_pct
                        and not self.is_kill_switch_active()
                        and rth_ready
                    ):
                        # Round 2 P1-A: NEVER lower a TP target below itself via limit-up clamping; skip staging outside today's band!
                        stg_sell_px_est = self._round_market_price(
                            tier_obj.target_price, bot.symbol, "up", clamp_limits=False
                        )
                        if self.market == "TW":
                            ld_ss, lu_ss = self._get_tw_price_limits(bot.symbol)
                            if (ld_ss and ld_ss > 0 and stg_sell_px_est < ld_ss - 1e-6) or (
                                lu_ss and lu_ss > 0 and stg_sell_px_est > lu_ss + 1e-6
                            ):
                                return None
                        free_sell = self._get_free_bot_sell_shares(bot)
                        qty = self._first_optimal_leg_qty(
                            "SELL",
                            min(max(tier_obj.planned_shares - tier_obj.filled_shares, 0), free_sell),
                            stg_sell_px_est,
                            bot.symbol,
                        )
                        if qty > 0:
                            now_stg = utc_now_iso()
                            if self._is_paper_broker():
                                staged_id = f"STG-{uuid.uuid4().hex[:8].upper()}"
                                tier_obj.status = "staged"
                                tier_obj.staged_order_id = staged_id
                                tier_obj.staged_at = now_stg
                                self.db.save_bot(bot)
                            else:
                                # P0-7 / P1-5: Verify broker health & DB match BEFORE placing staged SELL!
                                unhealthy_ev = self._check_broker_healthy_for_order()
                                if unhealthy_ev is not None:
                                    return None
                                stg_sell_px = stg_sell_px_est
                                stg_sell_tif = self._default_tif()
                                # Round 2 P3-4: Bill staged SELL fee against actual order lot (`Common` vs `IntradayOdd`)!
                                est_f = self._calc_fees(
                                    "SELL",
                                    qty,
                                    stg_sell_px,
                                    symbol=bot.symbol,
                                    order_type="LMT",
                                    tif=stg_sell_tif,
                                    actual_order_lot=(
                                        ("IntradayOdd" if qty < 1000 else "Common")
                                        if self.market == "TW"
                                        else None
                                    ),
                                )
                                stg_ord = OrderRecord(
                                    id=f"ord-{uuid.uuid4().hex[:8]}",
                                    broker_order_id="",
                                    broker_type=self.broker.broker_type,
                                    bot_id=bot.id,
                                    bot_name=bot.name,
                                    leg_type="tp_tier",
                                    leg_index=tier_obj.tier,
                                    cycle_count=bot.cycle_count,
                                    symbol=bot.symbol,
                                    action="SELL",
                                    order_type="LMT",
                                    tif=stg_sell_tif,
                                    quantity=qty,
                                    filled_quantity=0,
                                    cum_filled_value_usd=0.0,
                                    booked_fee_usd=0.0,
                                    limit_price=stg_sell_px,
                                    fill_price=None,
                                    notional_usd=est_f.gross_order_value_usd,
                                    fee_usd=est_f.total_fees_usd,
                                    status="pending_submit",
                                    submitted_et_date=session.et_date_str,
                                    effective_et_date=self._effective_order_date_for_session(session),
                                    note=f"逼近預掛{tier_desc}",
                                    created_at=now_stg,
                                    updated_at=now_stg,
                                )
                                with self.db.atomic():
                                    self.db.save_order(stg_ord)
                                    tier_obj.status = "staged"
                                    tier_obj.staged_order_id = stg_ord.id
                                    tier_obj.staged_at = now_stg
                                    self.db.save_bot(bot)

                                try:
                                    res = self._submit_order(
                                        BrokerOrderRequest(
                                            symbol=bot.symbol,
                                            action="SELL",
                                            quantity=qty,
                                            limit_price=stg_sell_px,
                                            order_type="LMT",
                                            tif=stg_sell_tif,
                                        ),
                                        order_id=stg_ord.id,
                                    )
                                    evidence.record_placement(self.db, stg_ord, res)
                                except (_KillSwitchBlockedOrder, MutationCancelledError) as exc:
                                    self._rollback_unsent_order(
                                        stg_ord.id,
                                        bot_id=bot.id,
                                        leg_type="tp_tier",
                                        leg_index=tier_obj.tier,
                                    )
                                    if isinstance(exc, MutationCancelledError):
                                        raise
                                    return None
                                bid = (res.broker_order_id or "").strip()
                                is_ambig = res.status == "unknown" or (
                                    res.status in ("submitted", "filled") and not bid
                                )
                                now_a = utc_now_iso()
                                with self.db.atomic():
                                    bot = self.db.get_bot(bot.id) or bot
                                    tier_obj = next((x for x in bot.tp_tiers if x.tier == tier_obj.tier), tier_obj)
                                    stg_ord.updated_at = now_a
                                    stg_ord.note = f"逼近預掛{tier_desc} | {res.message}"
                                    if is_ambig:
                                        stg_ord.status = "unknown"
                                        stg_ord.broker_order_id = bid
                                        self.db.save_order(stg_ord)
                                        tier_obj.status = "unknown"
                                        tier_obj.staged_order_id = stg_ord.id
                                        self.db.save_bot(bot)
                                        ev_u = {
                                            "event": "order_unknown",
                                            "order": stg_ord.model_dump(),
                                            "reason": res.message or "預掛停利單回應不明，已鎖定待對帳",
                                        }
                                        self._emit("order_unknown", ev_u)
                                        return ev_u
                                    if res.status == "rejected":
                                        stg_ord.status = "rejected"
                                        stg_ord.broker_order_id = bid or f"REJ-{uuid.uuid4().hex[:6]}"
                                        self.db.save_order(stg_ord)
                                        tier_obj.status = "waiting"
                                        tier_obj.staged_order_id = None
                                        tier_obj.staged_at = None
                                        self._record_bot_rejection(
                                            bot, res.message or "預掛停利單遭拒", side="SELL",
                                            error_code=getattr(res, "error_code", ""),
                                        )
                                        self.db.save_bot(bot)
                                        ev_r = {"event": "order_rejected", "order": stg_ord.model_dump(), "message": res.message}
                                        self._emit("order_rejected", ev_r)
                                        self._push_notifications([ev_r])
                                        return ev_r
                                    stg_ord.broker_order_id = bid
                                    if res.status == "filled":
                                        fill_p_s = res.fill_price or tier_obj.target_price
                                        ef = self._calc_fees(
                                            "SELL", qty, fill_p_s, exclude_order_id=stg_ord.id, symbol=bot.symbol
                                        )
                                        stg_ord.status = "filled"
                                        stg_ord.filled_quantity = qty
                                        stg_ord.cum_filled_value_usd = ledger_number(fill_p_s, qty, 1, 4)
                                        stg_ord.fill_price = fill_p_s
                                        stg_ord.notional_usd = ef.gross_order_value_usd
                                        stg_ord.fee_usd = ef.total_fees_usd
                                        stg_ord.booked_fee_usd = ef.total_fees_usd
                                        self.db.save_order(stg_ord)
                                        self.db.require_new_order_fill(
                                            stg_ord.id, bid, bot.symbol, "SELL", qty,
                                            qty, fill_p_s, ef.gross_order_value_usd, ef.total_fees_usd, now_a,
                                            time_verified=False,
                                        )
                                        return self._apply_sell_fill(
                                            bot, tier_obj, qty, fill_p_s, stg_ord, quote, is_complete=True,
                                            delta_gross_usd=ef.gross_order_value_usd, delta_fee_usd=ef.total_fees_usd,
                                        )
                                    stg_ord.status = "submitted"
                                    self.db.save_order(stg_ord)
                                    tier_obj.status = "staged"
                                    tier_obj.staged_order_id = bid
                                    tier_obj.staged_at = now_a
                                    self.db.save_bot(bot)

                            ev_s = {
                                "event": "order_staged",
                                "bot_id": bot.id,
                                "bot_name": bot.name,
                                "symbol": bot.symbol,
                                "action": "SELL",
                                "leg": f"TP{tier_obj.tier}",
                                "quantity": qty,
                                "price": tier_obj.target_price,
                                "distance_pct": dist_sell,
                                "reason": f"現價 {self._cur()}{eval_price:.2f} 逼近{tier_desc} {self._cur()}{tier_obj.target_price:.2f}（距 -{dist_sell:.2f}% <= {stage_pct:g}%），已自動預掛限價停利單",
                            }
                            self._emit("order_staged", ev_s)
                            return ev_s
                    return None

                # US: software touch-price TP1 / TP2 (TW TPs rest as real ROD orders at their targets, pass above)
                if self.market != "TW" and t1.status in ("waiting", "staged") and t1.planned_shares > 0:
                    ev = _eval_tp_tier(t1, bot.tp1_pct, "第 1 階停利")
                    if ev:
                        events.append(ev)
                        return events

                t1_done = t1.status == "filled" or t1.planned_shares == 0
                if self.market != "TW" and t1_done and t2.status in ("waiting", "staged") and t2.planned_shares > 0:
                    ev = _eval_tp_tier(t2, bot.tp2_pct, "第 2 階停利")
                    if ev:
                        events.append(ev)
                        return events

                # Tier 3: arm the trailing stop once TP1 & TP2 are done
                t2_done = t2.status == "filled" or t2.planned_shares == 0
                should_arm = (
                    (t1.status == "filled" and t2.status == "filled")
                    or (t1.planned_shares == 0 and t2.planned_shares == 0 and profit_pct >= bot.tp1_pct)
                    or (t1.status == "filled" and t2.planned_shares == 0 and profit_pct >= bot.tp2_pct)
                )
                if t1_done and t2_done and should_arm and not bot.trailing_armed and t3.planned_shares > 0:
                    bot.trailing_armed = True
                    bot.trailing_high_price = max(bot.trailing_high_price, eval_price)
                    if not bot.is_paused:
                        bot.status = "trailing"
                    t3.status = "armed"
                    t3.target_price = round(
                        bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2
                    )
                    self.db.save_bot(bot)

                # Wave 2 (A2): ONE protective-exit state (`exiting`) — no reprice cap, no 8% stop-chasing threshold
                _ = (in_backoff, in_auction)
                events.extend(self._drive_trailing_exit(bot, quote, session, eval_price, rth_ready=rth_ready))

            return events

    # ---------- Broker Order Status Sync, Partial Fills & Account Reconciliation ----------

    def _handle_broker_order_callback(self, upd: BrokerOrderUpdate) -> None:
        """Thread-safe callback invoked immediately when Shioaji pushes an order/deal update."""
        try:
            bid = upd.broker_order_id
            events = self._dispatch_sync_updates([bid], {bid: upd}, self.get_market_session().et_date_str)
            if events:
                self._push_notifications(events)
                self._emit("refresh", {"events": events})
        except CorruptRowError as cre:
            logger.critical(
                "Corrupt %s row id=%s prevented callback settlement for %s",
                cre.table,
                cre.row_id,
                upd.broker_order_id,
            )
            if cre.table == "custom_etfs":
                self._report_corrupt_custom_etfs(
                    [{"etf_id": cre.row_id, "ticker": cre.label, "error": str(cre.cause)}]
                )
            elif cre.table == "bots":
                self._report_corrupt_bots(
                    [{"bot_id": cre.row_id, "symbol": cre.label, "status": "corrupt", "error": str(cre.cause)}]
                )
        except Exception:
            logger.exception("Error processing broker order callback for %s", upd.broker_order_id)

    def _revert_bot_leg_after_cancel(self, order: OrderRecord) -> None:
        """P1-3: Only revert a bot leg if the cancelled order belongs to the CURRENT cycle AND owns staged_order_id!"""
        if not order.bot_id or order.leg_type == "custom_etf":
            return
        bot = self.db.get_bot(order.bot_id)
        if not bot:
            return
        if order.cycle_count is not None and order.cycle_count != bot.cycle_count:
            return
        if bot.custom_etf_id:
            self._refresh_etf_basket_status(bot)
            self.db.save_bot(bot)
            return
        order_refs = {ref for ref in (order.id, order.broker_order_id) if ref}
        changed = False
        revertable = ("submitted", "staged", "cancel_pending", "unknown")
        if order.leg_type == "tranche":
            for tr in bot.tranches:
                if tr.index == order.leg_index and tr.status in revertable:
                    if tr.staged_order_id and order_refs and tr.staged_order_id not in order_refs:
                        continue
                    # P0-2: Never unlock tranche to `waiting` if another sibling BUY order is still open!
                    open_sibs = self._open_buy_orders_for_tranche(
                        bot.id, tr.index, bot.cycle_count, exclude_order_id=order.id
                    )
                    if open_sibs:
                        any_unk = any(s.status in ("unknown", "needs_review") for s in open_sibs)
                        tr.status = "unknown" if any_unk else "submitted"
                        tr.staged_order_id = open_sibs[0].broker_order_id or open_sibs[0].id
                    else:
                        tr.status = "filled" if (tr.filled_shares >= tr.planned_shares and tr.planned_shares > 0) else "waiting"
                        tr.staged_order_id = None
                        tr.staged_at = None
                    changed = True
        elif order.leg_type == "tp_tier":
            for t in bot.tp_tiers:
                if t.tier == order.leg_index and t.status in (*revertable, "exiting"):
                    if t.staged_order_id and order_refs and t.staged_order_id not in order_refs and t.status != "exiting":
                        sibs_left = [o for o in self._open_tier_sell_orders(bot, t.tier) if o.id != order.id]
                        if sibs_left:
                            continue
                    t.status = self._idle_tier_status(bot, t, exclude_order_id=order.id)  # type: ignore[assignment]
                    if t.status in ("waiting", "armed", "filled", "exiting"):
                        open_left = [o for o in self._open_tier_sell_orders(bot, t.tier) if o.id != order.id]
                        if not open_left:
                            t.staged_order_id = None
                            t.staged_at = None
                    changed = True
            if changed and bot.strategy_type == "wide_grid" and bot.total_shares > 0:
                bot.tp_tiers = compute_tp_tiers(
                    total_shares=bot.total_shares,
                    avg_cost=bot.avg_cost,
                    tp1_pct=bot.tp1_pct,
                    tp2_pct=bot.tp2_pct,
                    trailing_stop_pct=bot.trailing_stop_pct,
                    trailing_high_price=bot.trailing_high_price,
                    trailing_armed=bot.trailing_armed,
                    existing_tiers=bot.tp_tiers,
                    market=self.market,
                    symbol=bot.symbol,
                )
        if changed:
            self.db.save_bot(bot)

    def _order_for_update(self, upd: BrokerOrderUpdate) -> Optional[OrderRecord]:
        matches = self.db.list_orders_by_broker_id(upd.broker_order_id)
        if len(matches) > 1:
            matches = [o for o in matches if evidence.owns(
                o, upd, require_day=True, fallback_day=self._order_et_date(o))]
            return matches[0] if len(matches) == 1 else None
        return matches[0] if matches else self.db.get_order_by_id(upd.broker_order_id)

    def _process_single_order_update(
        self,
        upd: BrokerOrderUpdate,
        manual_fee_override: Optional[float] = None,
        capture_deltas: Optional[dict[str, Any]] = None,
        *,
        watch_day: Optional[str] = None,
        fill_slice: Optional[evidence.FillSlice] = None,
        missing_fill_time: bool = False,
        placement: bool = False,
    ) -> Optional[dict[str, Any]]:
        """Apply broker order update atomically (P0-3 late-fill recovery, P1-5 single tx, P1-6 delta fee, P1-11 deals fix)."""
        with self._engine_lock:
            target = (capture_deltas or {}).get("target_order_id")
            order = self.db.get_order_by_id(target) if target else self._order_for_update(upd)
            if not order:
                return None
            if not target:
                if not isinstance(upd, BrokerOrderUpdate):
                    return self._quarantine_fill(order, "券商委託回報缺少必要欄位，未變更帳款，請核對成交明細。")
                if not self._owns_broker_account(upd, order):
                    return None
                day = self._order_et_date(order)
                if (upd.trade_date_ymd and day and upd.trade_date_ymd != day
                        and not upd.identity_conflict):
                    return None  # Broker IDs are reused across sessions.
                if (evidence.owns(order, upd, require_day=True, fallback_day=day)
                        and evidence.matching_deal_session(order, upd, day)
                        and not evidence.account_matches(self.db, order.id, upd.account_identity, bind=True)):
                    return None
            if not target and order.status == "filled" and not order.tentative_fill_price:
                if ((watch_day and self._order_et_date(order) != watch_day)
                        or order.manually_filled or order.manual_fill_reversed or order.broker_order_id.startswith("MANUAL-")
                        or self.db.get_kv("review_closed:" + order.id)
                        or not evidence.owns(order, upd, require_day=upd.sdk_report, fallback_day=self._order_et_date(order))):
                    return None

            now = utc_now_iso()
            if order.leg_type == "custom_etf":
                self.db.delete_kv("etf_working:" + order.id)
            if not self.db.booked_fills_match(order):
                return self._quarantine_fill(order, "本機成交明細與帳本不符，未變更帳款。請核對逐筆成交。")
            prev_filled = order.filled_quantity
            broker_fill_time = None
            if not target:
                report = upd
                # Check the entire observation against durable quantity floors and conflicts.
                # An intermediate prefix can be smaller than a previously observed final quantity.
                upd, problem = evidence.check_update(
                    self.db, order, upd, paper=self._is_paper_broker(), fallback_day=self._order_et_date(order)
                )
                if problem:
                    return self._quarantine_fill(order, problem, upd)
                if ((self.market == "US" or order.broker_type.startswith("shioaji"))
                        and (upd.filled_qty > prev_filled or order.tentative_fill_price)
                        and evidence.missing_deal_time(self.db, order, upd, paper=self._is_paper_broker())):
                    return self._quarantine_fill(
                        order, "逐筆成交時間不完整，無法核對成交順序，暫停入帳。", upd, missing_fill_time=True)
                if (upd.filled_qty > prev_filled and fill_slice is None
                        and upd.deals and not evidence.incomplete_deals(upd)
                        and any(evidence.deal_time(d) for d in upd.deals)):
                    parts = evidence.fill_slices(order, upd)
                    if not parts:
                        return self._quarantine_fill(order, "逐筆成交無法對應累計股數或金額，請核對成交明細。", upd)
                    result = None
                    for part in parts:
                        result = self._process_single_order_update(
                            report, manual_fee_override, capture_deltas, watch_day=watch_day, fill_slice=part,
                            placement=placement)
                        if not result or result.get("event") == "order_needs_review":
                            break
                    return result
                if fill_slice is not None:
                    if (fill_slice.order_id != order.id
                            or fill_slice.cumulative_qty - int(fill_slice.deal.quantity) != prev_filled):
                        return None  # Earlier slice failed or a callback already advanced the order.
                    upd = fill_slice.prefix(report)
                    broker_fill_time = fill_slice.created_at
                elif (self.market == "TW" and upd.price_is_tentative and not prev_filled
                      and len(upd.deals) == 1 and upd.deals[0].quantity == upd.filled_qty):
                    # A later poll is not evidence that this purchase followed a sale.
                    broker_fill_time = evidence.deal_time(upd.deals[0])
                elif self.market == "US" and upd.filled_qty > prev_filled and (
                        missing_fill_time or self.db.get_kv("evidence_pending:" + order.id) == "us_fill_timestamps"):
                    return self._quarantine_fill(
                        order, "多筆美股成交缺少可核對的逐筆成交時間，暫停入帳，請核對成交順序與手續費。",
                        upd, missing_fill_time=missing_fill_time,
                    )
                if (order.leg_type == "custom_etf" and evidence.working(upd)
                        and (self._is_paper_broker() or upd.trade_date_ymd)):
                    self.db.set_kv("etf_working:" + order.id, etf_execution.working_proof(upd.broker_order_id, upd.filled_qty))
                if order.pricing_requires_deals and upd.price_is_tentative and upd.filled_qty == prev_filled:
                    # An aggregate-only poll cannot replace an already booked execution or lift its deal lock.
                    keep_price = prev_filled and order.status == "needs_review" and not order.tentative_fill_price
                    with self.db.atomic():
                        order.tentative_fill_price = not keep_price
                        self.db.set_kv("deals_gross_pending:" + order.id, now)
                        self.db.save_order(order)
                    if keep_price:
                        return None
            fill_time = broker_fill_time or now
            confirm_time = (not target and prev_filled and upd.deals
                            and all(evidence.deal_time(d) for d in upd.deals)
                            and self.db.get_kv("unverified_fill_time:" + order.id))
            new_filled = min(max(int(upd.filled_qty), prev_filled), order.quantity)
            delta_qty = new_filled - prev_filled
            raw_price = upd.avg_fill_price or order.fill_price or order.limit_price
            order.updated_at = now
            exact_value = getattr(upd, "exact_cum_value", None)
            exact_gross = getattr(upd, "exact_cum_gross", None)
            exact_price = getattr(upd, "exact_avg_fill_price", None)
            if exact_value is None and exact_price is not None:
                exact_value = allocate(exact_price, new_filled, 1, 4)
            reason = "成交均價或新增成交價格與原限價不符，帳款未變更，仍保留圈存。請核對成交明細。"
            if new_filled and (
                not math.isfinite(raw_price) or raw_price <= 0
                or not within_limit(order, raw_price, new_filled, exact_value, exact_gross)
                or (exact_price is not None and not within_limit(order, exact_price, new_filled))
            ):
                return self._quarantine_fill(order, reason, upd)
            cum_avg_p = ledger_number(raw_price, places=4)

            # P2-2: Run tentative-price correction BEFORE any fractional terminal check when no new whole-share delta,
            # so a previously booked fill with a tentative price is corrected instead of skipped or downgraded!
            price_corr_ev: Optional[dict[str, Any]] = None
            if (
                delta_qty == 0
                and not upd.has_fractional_fill
                and (order.tentative_fill_price or confirm_time)
                and not upd.price_is_tentative
                and order.filled_quantity > 0
                and upd.avg_fill_price is not None
                and upd.avg_fill_price > 0
            ):
                if (upd.deals or cum_avg_p != order.fill_price or exact_value is not None or exact_gross is not None
                        or self.db.get_kv("confirmed_fill_prefix:" + order.id) is not None
                        or manual_fee_override is not None):
                    try:
                        price_corr_ev = self._apply_tentative_price_correction(
                            order, cum_avg_p, fee_override=manual_fee_override,
                            exact_value=exact_value, exact_gross=exact_gross, deals=upd.deals,
                        )
                    except InconsistentFill as exc:
                        return self._quarantine_fill(order, str(exc))
                else:
                    with self.db.atomic():
                        order.tentative_fill_price = order.pricing_requires_deals = False
                        self.db.delete_kv("deals_gross_pending:" + order.id)
                        self.db.delete_kv("price_conflict:" + order.id)
                        self.db.save_order(order)

            if not target and not delta_qty:
                recovered = self._recover_verified_order(order, upd)
                if not placement and not recovered and evidence.working(upd) and order.status in ("submitted", "partially_filled"):
                    self._resolve_deferred_t1(order)
                if recovered:
                    if price_corr_ev:
                        price_corr_ev["order"] = order.model_dump()
                    return price_corr_ev or recovered

            # P2-2: NEVER downgrade an order whose `filled_quantity` already equals `quantity`!
            if order.filled_quantity >= order.quantity:
                return price_corr_ev

            # P2-1 & P2-2 (Shioaji v1.8.0 Decimal fills):
            # - Working orders (`submitted`/`partially_filled`) NEVER route to `needs_review` on fractional partials;
            #   whole-share increments book normally while the order stays open (so `[0.5, 2.5] -> 3` settles cleanly!).
            # - ONLY TERMINAL orders (`filled`/`cancelled`/`rejected`) with a fractional cumulative total route to
            #   `needs_review`, and ONLY when `exact_q` exceeds any operator-acknowledged `acknowledged_fractional_qty`.
            is_terminal_upd = upd.status in ("filled", "cancelled", "rejected")
            if upd.has_fractional_fill and is_terminal_upd:
                exact_q = (
                    round(float(upd.exact_filled_qty), 6)
                    if upd.exact_filled_qty is not None
                    else float(upd.filled_qty)
                )
                ack_q = order.acknowledged_fractional_qty
                if ack_q is not None and exact_q <= float(ack_q) + 1e-6:
                    # Operator already manually resolved this exact fractional fill — do NOT undo resolution!
                    return price_corr_ev
                if order.status == "needs_review":
                    if (
                        order.last_fractional_qty is None
                        or abs(exact_q - float(order.last_fractional_qty)) > 1e-6
                    ):
                        order.last_fractional_qty = exact_q
                        self.db.save_order(order)
                    return price_corr_ev
                exact_q_txt = f"{exact_q:g}"
                with self.db.atomic():
                    order.status = "needs_review"
                    order.last_fractional_qty = exact_q
                    order.updated_at = now
                    order.note = (
                        f"{order.note} | 券商終態回報含碎股（非整數股）成交（{exact_q_txt} 股 @ "
                        f"{self._cur()}{float(upd.avg_fill_price or order.limit_price):.4f}），本機僅支援整數股入帳，已轉待人工核對"
                    )
                    self.db.save_order(order)
                    self._set_bot_leg_status(order, "unknown")
                ev_frac = {
                    "event": "order_needs_review",
                    "order": order.model_dump(),
                    "reason": f"委託 {order.symbol} 券商終態回報含碎股（非整數股）成交（{exact_q_txt} 股），為防整數股帳本截斷失真已轉待人工核對",
                }
                self._emit("order_needs_review", ev_frac)
                return ev_frac

            # P0-3: ALWAYS settle new fills even if local order was previously marked terminal (late fill recovery!)
            if delta_qty > 0:
                was_terminal = order.status in ("cancelled", "rejected", "needs_review", "expired")
                prev_cum_val = (
                    decimal_amount(order.cum_filled_value_usd)
                    if order.cum_filled_value_usd > 0
                    else allocate(order.fill_price or order.limit_price, prev_filled, 1, 4)
                )
                cumulative_value = (allocate(exact_value, places=4) if exact_value is not None
                                    else allocate(cum_avg_p, new_filled, 1, 4))
                cumulative_gross = cents(exact_gross if exact_gross is not None else cumulative_value)
                booked = order.notional_usd if order.notional_usd > 0 else cents(prev_cum_val)
                correct_prior = False
                if prev_filled and (order.tentative_fill_price or confirm_time) and upd.avg_fill_price and not upd.price_is_tentative:
                    prefix = self.db.get_kv("confirmed_fill_prefix:" + order.id)
                    try:
                        if fill_slice is not None:
                            target_val = allocate(fill_slice.prior_value, places=4)
                            target_gross = cents(fill_slice.prior_value)
                        else:
                            target_val, target_gross = prior_fill_targets(
                                order, self.db.list_order_fills(order.id), prefix, new_filled, cumulative_value,
                                cumulative_gross, prefix_value=self.db.get_kv("confirmed_fill_value:" + order.id) if prefix else None,
                            )
                    except InconsistentFill as exc:
                        return self._quarantine_fill(order, str(exc))
                    correct_prior = (fill_slice is not None or prefix is not None or (prev_cum_val, booked) != (target_val, target_gross)
                                     or manual_fee_override is not None and manual_fee_override < order.booked_fee_usd)
                    prev_cum_val, booked = target_val, target_gross
                delta_val = cumulative_value - prev_cum_val
                if prev_filled and (upd.avg_price_is_fallback or
                                    (upd.price_is_tentative and (delta_val <= 0 or cumulative_gross <= booked))):
                    # A protective limit prices only the new shares. The confirmed prefix is immutable.
                    delta_val = allocate(cum_avg_p, delta_qty, 1, 4)
                    cumulative_value = prev_cum_val + delta_val
                    cumulative_gross = cents(booked, cents(delta_val))
                    cum_avg_p = ledger_number(cumulative_value, 1, new_filled, 4)
                delta_fill_p = ledger_number(delta_val, 1, delta_qty, 4)
                delta_gross_usd = cents(cumulative_gross, -booked if prev_filled else 0)
                if (delta_val <= 0 or delta_gross_usd <= 0
                        or not within_limit(order, delta_fill_p, delta_qty, delta_val)
                        or not within_limit(order, cum_avg_p, new_filled, cumulative_value, cumulative_gross)):
                    return self._quarantine_fill(order, reason, upd)

                # P1-6 & P1-4: Exact cumulative fee minus already-booked fee billed against the ACTUAL order lot
                # (`Common` vs `IntradayOdd`, never re-optimized on partial fills!) -> zero fee drift!
                tw_actual_lot_upd: Optional[Literal["Common", "IntradayOdd"]] = (
                    ("IntradayOdd" if int(order.quantity) < 1000 else "Common")
                    if self.market == "TW"
                    else None
                )
                eff_total_fee = cents(manual_fee_override or 0)
                if self.market == "TW" and manual_fee_override is None:
                    eff_total_fee = self._calc_fees(
                        order.action, new_filled, cumulative_gross / new_filled,
                        exclude_order_id=order.id, symbol=order.symbol, order_type=order.order_type,
                        tif=order.tif, actual_order_lot=tw_actual_lot_upd,
                    ).total_fees_usd
                is_fully_filled = new_filled >= order.quantity
                is_cancelled_remainder = (upd.status in ("cancelled", "rejected") and not is_fully_filled
                                          and not upd.unverified_cancel)
                was_cancel_pending = evidence.cancelling(order) or self.is_kill_switch_active()
                cancel_locked = upd.unverified_cancel or bool(self.db.get_kv("unverified_cancel:" + order.id))
                if cancel_locked and not was_cancel_pending and self._verified_after_cancel_anomaly(order, upd):
                    cancel_locked = False
                evidence_pending = self.db.get_kv("evidence_pending:" + order.id)
                if evidence_pending and not (upd.price_is_tentative or upd.unverified_cancel):
                    evidence_pending = not (self._is_paper_broker() or upd.trade_date_ymd)

                # Pre-fetch quote OUTSIDE atomic tx if needed for sell fill
                sell_quote: Optional[Quote] = None
                if order.action == "SELL" and order.bot_id and order.leg_type not in ("spot", "custom_etf"):
                    sell_quote = self.broker.get_quote(order.symbol)

                # P1-5 / P1-3: Entire fill settlement wrapped in ONE BEGIN IMMEDIATE SQLite transaction!
                correction = None
                try:
                    with self.db.atomic():
                        tx_is_etf = bool(order.leg_type == "custom_etf" and order.bot_id)
                        self._materialize_opening_fill(order)
                        if correct_prior:
                            prior_fee = (cents(allocate(eff_total_fee, prev_filled, new_filled))
                                         if manual_fee_override is not None else None)
                            correction = self._apply_tentative_price_correction(
                                order, ledger_number(prev_cum_val, 1, prev_filled),
                                exact_value=prev_cum_val, exact_gross=booked, fee_override=prior_fee,
                                deals=fill_slice.deals[:fill_slice.index] if fill_slice else (),
                                capture=capture_deltas if capture_deltas is not None else {},
                            )
                        schedule = slice_fees = None
                        deal_seq = (
                            fill_slice.seq if fill_slice is not None
                            else (upd.deals[0].seq if len(upd.deals) == 1 else None)
                        )
                        if self.market == "US" and manual_fee_override is None:
                            (eff_total_fee, slice_fees), schedule = self._us_fill_plan(
                                order, fill_time, delta_qty, delta_gross_usd, deal_seq)
                        if manual_fee_override is not None and eff_total_fee < order.booked_fee_usd:
                            raise InconsistentFill("累計手續費不得低於已入帳手續費，請核對輸入")
                        delta_fee_usd = incremental_fee(eff_total_fee, order.booked_fee_usd)
                        late_owner = spot_replay.before_fill(self.db, order, fill_time, deal_seq)
                        inserted = self.db.record_order_fill(
                            order_id=order.id,
                            broker_order_id=order.broker_order_id,
                            symbol=order.symbol,
                            action=order.action,
                            delta_qty=delta_qty,
                            cum_filled_qty=new_filled,
                            fill_price=delta_fill_p,
                            notional_usd=delta_gross_usd,
                            fee_usd=delta_fee_usd,
                            created_at=fill_time,
                            deal_seq=deal_seq,
                            time_verified=bool(broker_fill_time),
                        )
                        if not inserted:
                            raise InconsistentFill("本機成交明細重複，未更動帳款。請核對券商紀錄。")

                        if self.market == "US" and upd.deals and not evidence.deal_time(upd.deals[0]):
                            latest = self.db.list_order_fills(order.id)[-1]
                            self.db.set_kv("untimed_fill:" + latest["id"], "1")
                        order.filled_quantity = new_filled
                        order.cum_filled_value_usd = ledger_number(cumulative_value)
                        order.fill_price = cum_avg_p
                        was_tentative = order.tentative_fill_price
                        order.tentative_fill_price = bool(
                            upd.price_is_tentative or upd.avg_fill_price is None or upd.avg_fill_price <= 0
                        )
                        if order.tentative_fill_price and prev_filled and not was_tentative:
                            self.db.set_kv("confirmed_fill_prefix:" + order.id, str(prev_filled))
                            self.db.set_kv("confirmed_fill_value:" + order.id, str(prev_cum_val))
                        elif not order.tentative_fill_price:
                            self.db.delete_kv("confirmed_fill_prefix:" + order.id)
                            self.db.delete_kv("confirmed_fill_value:" + order.id)
                        if order.tentative_fill_price:
                            self.db.set_kv("deals_gross_pending:" + order.id, now)
                        else:
                            order.pricing_requires_deals = False
                            self.db.delete_kv("deals_gross_pending:" + order.id)
                            self.db.delete_kv("price_conflict:" + order.id)
                        order.status = (
                            "filled"
                            if is_fully_filled
                            else (
                                "cancelled"
                                if is_cancelled_remainder
                                else ("cancel_pending" if was_cancel_pending else "partially_filled")
                            )
                        )
                        if is_cancelled_remainder and upd.status == "rejected":
                            order.reject_category = classify_rejection(upd.message)
                        if not target and (
                            (not is_fully_filled and not is_cancelled_remainder
                             and (cancel_locked or evidence_pending or not evidence.working(upd)))
                            or (order.tentative_fill_price and (upd.unverified_cancel or order.review_kind == "deal_anomaly"))
                        ):
                            order.status = "needs_review"
                            if cancel_locked:
                                order.review_kind = "cancel_unverified"
                                self.db.set_kv("unverified_cancel:" + order.id, now)
                            self.db.set_kv("evidence_pending:" + order.id, now)
                        else:
                            order.review_kind = None
                            self.db.delete_kv("identity_conflict:" + order.id)
                            self.db.delete_kv("unverified_cancel:" + order.id)
                            if fill_slice is None or new_filled == report.filled_qty:
                                self.db.delete_kv("evidence_pending:" + order.id)
                            if order.status == "cancel_pending" and not order.next_cancel_retry_at:
                                order.next_cancel_retry_at = now
                        order.notional_usd = cumulative_gross
                        order.booked_fee_usd = cents(order.booked_fee_usd, delta_fee_usd)
                        order.fee_usd = order.booked_fee_usd
                        if not upd.has_fractional_fill:
                            order.last_fractional_qty = None
                        if upd.message:
                            order.note = f"{order.note} | 券商回報({new_filled}/{order.quantity}): {upd.message}"
                        self.db.save_order(order)

                        result_ev: dict[str, Any]
                        late_sale = late_owner and order.action == "SELL" and order.bot_id and order.leg_type != "spot"
                        if tx_is_etf and order.bot_id:
                            # P1-1: Let CorruptRowError roll back tx & propagate to sync/callback handler (NEVER book to spot!)
                            etf = self.db.get_custom_etf_checked(order.bot_id)
                            if not etf:
                                logger.critical(
                                    "Fill arrived for missing custom_etf=%s order=%s; settling into spot/cash",
                                    order.bot_id,
                                    order.broker_order_id,
                                )
                                spot_res = self._apply_spot_fill(
                                    order,
                                    delta_qty,
                                    delta_fill_p,
                                    delta_gross_usd=delta_gross_usd,
                                    delta_fee_usd=delta_fee_usd,
                                )
                                result_ev = {
                                    "event": "late_fill_recovered",
                                    "order": order.model_dump(),
                                    "delta_qty": delta_qty,
                                    "broker_cash_usd": spot_res["broker_cash_usd"],
                                }
                            else:
                                etf_res = self._apply_custom_etf_fill(
                                    etf,
                                    order,
                                    delta_qty,
                                    delta_fill_p,
                                    delta_gross_usd=delta_gross_usd,
                                    delta_fee_usd=delta_fee_usd,
                                    sale_replay=self._prepare_late_sale(order, etf, delta_qty, capture_deltas)
                                    if late_sale else None,
                                )
                                ev_type = "order_filled" if is_fully_filled else "order_partial_filled"
                                result_ev = {
                                    "event": ev_type,
                                    "order": order.model_dump(),
                                    "delta_qty": delta_qty,
                                    "broker_cash_usd": etf_res["broker_cash_usd"],
                                }
                        elif order.leg_type == "spot" or not order.bot_id:
                            spot_res = self._apply_spot_fill(
                                order,
                                delta_qty,
                                delta_fill_p,
                                delta_gross_usd=delta_gross_usd,
                                delta_fee_usd=delta_fee_usd,
                            )
                            ev_type = "order_filled" if is_fully_filled else "order_partial_filled"
                            result_ev = {
                                "event": ev_type,
                                "order": order.model_dump(),
                                "delta_qty": delta_qty,
                                "broker_cash_usd": spot_res["broker_cash_usd"],
                            }
                        else:
                            # P1-1: Let CorruptRowError roll back tx & propagate to sync/callback handler (NEVER book to spot!)
                            bot = self.db.get_bot_checked(order.bot_id)
                            if not bot:
                                # Fallback: even if bot is somehow absent, settle cash/manual position so fill is NEVER dropped!
                                logger.critical("Fill arrived for missing bot_id=%s order=%s; settling into spot/cash", order.bot_id, order.broker_order_id)
                                spot_res = self._apply_spot_fill(
                                    order,
                                    delta_qty,
                                    delta_fill_p,
                                    delta_gross_usd=delta_gross_usd,
                                    delta_fee_usd=delta_fee_usd,
                                )
                                result_ev = {
                                    "event": "late_fill_recovered",
                                    "order": order.model_dump(),
                                    "delta_qty": delta_qty,
                                    "broker_cash_usd": spot_res["broker_cash_usd"],
                                }
                            elif order.action == "BUY":
                                tranche = (
                                    next((t for t in bot.tranches if t.index == order.leg_index), None)
                                    if order.leg_type == "tranche"
                                    else None
                                )
                                result_ev = self._apply_buy_fill(
                                    bot,
                                    tranche,
                                    delta_qty,
                                    delta_fill_p,
                                    order,
                                    is_complete=is_fully_filled,
                                    delta_gross_usd=delta_gross_usd,
                                    delta_fee_usd=delta_fee_usd,
                                )
                            else:
                                tier = (
                                    next((t for t in bot.tp_tiers if t.tier == order.leg_index), None)
                                    if order.leg_type == "tp_tier"
                                    else None
                                )
                                q_sell = sell_quote or self.broker.get_quote(bot.symbol)
                                result_ev = self._apply_sell_fill(
                                    bot,
                                    tier,
                                    delta_qty,
                                    delta_fill_p,
                                    order,
                                    q_sell,
                                    is_complete=is_fully_filled,
                                    delta_gross_usd=delta_gross_usd,
                                    delta_fee_usd=delta_fee_usd,
                                    sale_replay=self._prepare_late_sale(order, bot, delta_qty, capture_deltas)
                                    if late_sale else None,
                                )

                        if late_owner:
                            if not order.bot_id or order.leg_type == "spot":
                                spot_replay.replay(self.db, order, capture=capture_deltas)
                            elif not late_sale:
                                latest = self.db.list_order_fills(order.id)[-1]
                                self._apply_tentative_price_correction(
                                    order, order.fill_price, fee_override=order.booked_fee_usd, fee_only=True,
                                    appended_id=latest["id"], capture=capture_deltas if capture_deltas is not None else {})
                                if "bot" in result_ev:
                                    result_ev["bot"] = self.db.get_bot_checked(order.bot_id).model_dump()
                            result_ev["order"] = order.model_dump()
                            result_ev["broker_cash_usd"] = self.db.get_pools().broker_cash_usd
                        if (slice_fees and slice_fees["pending"] != delta_fee_usd and prev_filled
                                and eff_total_fee == order.booked_fee_usd):
                            # A flat minimum may move to a larger slice even without a new cash debit.
                            latest = self.db.list_order_fills(order.id)[-1]
                            slice_fees[latest["id"]] = slice_fees.pop("pending")
                            self._apply_tentative_price_correction(
                                order, order.fill_price, fee_override=eff_total_fee, fee_only=True,
                                slice_fees=slice_fees, capture={})
                        if schedule:
                            if capture_deltas is not None and capture_deltas.get("manual_review"):
                                # A prefix correction and a new execution belong to one review.
                                before = capture_deltas.get("fee_schedule", schedule)[0]
                                capture_deltas["fee_schedule"] = before, schedule[1]
                            else:
                                self._cascade_us_fees(order.id, *schedule)
                            result_ev["broker_cash_usd"] = self.db.get_pools().broker_cash_usd

                        # The synchronous split loop still owns all unsent legs until it returns.
                        if not target and not placement and upd.status in ("partially_filled", "filled", "submitted"):
                            self._resolve_deferred_t1(order)
                        if is_cancelled_remainder:
                            self._revert_bot_leg_after_cancel(order)
                            if capture_deltas is not None:
                                order.user_cancel_requested = True
                                self.db.save_order(order)
                            elif upd.status == "cancelled" and not was_cancel_pending and self._order_session_closed(order):
                                self._settle_session_expiry(order)
                            else:
                                self.db.delete_kv("deferred_t1_plan:" + order.id)
                                if upd.status == "cancelled" and order.closure_cancel_date:
                                    self._roll_closure_cancelled_order(order)  # typhoon-day cancel
                except InconsistentFill as exc:
                    if capture_deltas is not None:
                        raise
                    return self._quarantine_fill(order, str(exc))

                if correction:
                    if capture_deltas is not None:
                        capture_deltas["correction"] = correction
                    else:
                        self._emit("order_price_corrected", correction)

                # Refresh live balance cache after ANY fill / partial fill so subsequent BUYs re-verify real buying power.
                # R2 P2-A: Keep ORIGINAL `est_gross`/`est_net` even across partial & full fills! Mark completed
                # BUY orders `closed_pending_drop=True` so a lagging broker balance drop for order A is absorbed
                # by A itself and NEVER prematurely releases a later open order B!
                rem_after_fill = max(order.quantity - order.filled_quantity, 0)
                with self._bal_cache_lock:
                    if order.id in self._post_bal_snap_buy_orders and order.action == "BUY":
                        entry = dict(self._post_bal_snap_buy_orders[order.id])
                        entry["remaining_qty"] = rem_after_fill
                        if is_fully_filled or is_cancelled_remainder or rem_after_fill <= 0:
                            entry["closed_pending_drop"] = True
                        self._post_bal_snap_buy_orders[order.id] = entry
                self._invalidate_live_balance_cache()

                # P1-12: If this sell fill exited flat and rolled cycle_count, cancel lingering old-cycle BUY orders!
                reset_bid = result_ev.pop("_cycle_reset_bot_id", None) if isinstance(result_ev, dict) else None
                prev_cyc = result_ev.pop("_prev_cycle_count", None) if isinstance(result_ev, dict) else None
                if reset_bid and prev_cyc is not None:
                    if capture_deltas is not None:
                        capture_deltas["reset"] = (reset_bid, prev_cyc)
                    else:
                        self._cancel_old_cycle_open_orders(reset_bid, prev_cyc)

                if was_terminal:
                    late_ev = {
                        "event": "late_fill_recovered",
                        "order": order.model_dump(),
                        "delta_qty": delta_qty,
                    }
                    logger.warning(
                        "Late fill recovered on terminal order %s (+%d shares)",
                        order.broker_order_id,
                        delta_qty,
                    )
                    self._emit("late_fill_recovered", late_ev)
                    self._push_notifications([late_ev])
                return result_ev

            if price_corr_ev is not None and upd.status not in ("cancelled", "rejected"):
                return price_corr_ev

            if order.status in ("filled", "cancelled", "rejected", "expired"):
                return None

            if upd.status in ("cancelled", "rejected"):
                unrequested_cancel = upd.status == "cancelled" and order.status in ("submitted", "partially_filled")
                session_over = unrequested_cancel and self._order_session_closed(order)
                if (
                    unrequested_cancel
                    and not session_over
                    and self.market == "TW"
                    and order.bot_id
                    and order.leg_type in ("tranche", "tp_tier")
                    and not (order.leg_type == "tp_tier" and order.leg_index == 3)
                ):
                    # Wave 2: a resting TW bot order cancelled outside GridTrader (broker app) is respected for the
                    # rest of the day instead of being re-placed seconds later; it resumes next trading day.
                    self._hold_bot_leg_after_user_cancel(
                        order.bot_id, order.leg_type, order.leg_index, order.cycle_count, order.symbol
                    )
                with self.db.atomic():
                    order.status = upd.status
                    order.review_kind = None
                    if upd.status == "rejected":
                        order.reject_category = classify_rejection(upd.message)
                    for prefix in ("unverified_cancel:", "identity_conflict:", "evidence_pending:",
                                   "cancel_observed_qty:", "cancel_observed_qty_e8:"):
                        self.db.delete_kv(prefix + order.id)
                    if upd.message:
                        order.note = f"{order.note} | 券商回報：{upd.message}"
                    self.db.save_order(order)
                    self._revert_bot_leg_after_cancel(order)
                    roll_ev = self._settle_session_expiry(order) if session_over else None
                    if not session_over:
                        self.db.delete_kv("deferred_t1_plan:" + order.id)
                    # P0-1: Asynchronous rejection MUST increment bot reject backoff/auto-pause!
                    if upd.status == "rejected" and order.bot_id and order.leg_type != "custom_etf":
                        bot_rej = self.db.get_bot_checked(order.bot_id)
                        if bot_rej and bot_rej.custom_etf_id:
                            self._note_etf_leg_failure(order, upd.message or "券商事後拒單")
                        elif bot_rej:
                            self._record_bot_rejection(
                                bot_rej, upd.message or "券商事後拒單", side=order.action
                            )
                            self.db.save_bot(bot_rej)
                    reconciled = self._reconcile_executed_rejection(order) if upd.status == "rejected" and not target else None
                if reconciled:
                    self._emit("compensation_reconciled", reconciled)
                with self._bal_cache_lock:
                    self._post_bal_snap_buy_orders.pop(order.id, None)
                self._invalidate_live_balance_cache()
                ev_type = "order_cancelled" if upd.status == "cancelled" else "order_rejected"
                ev = {
                    "event": ev_type,
                    "order": order.model_dump(),
                    "reason": upd.message or upd.status,
                }
                if roll_ev:
                    ev["intent_rolled"] = roll_ev.get("compensation") or roll_ev.get("item")
                elif not session_over and upd.status == "cancelled" and order.closure_cancel_date:
                    # Red-team P2-1: the engine cancelled it for an observed closure -> re-queue the manual intent
                    roll_ev = self._roll_closure_cancelled_order(order)
                    if roll_ev:
                        ev["intent_rolled"] = roll_ev.get("compensation")
                self._emit(ev_type, ev)
                if upd.status == "rejected":
                    self._push_notifications([ev])
                return ev

            if self._is_inactive_pending(upd):
                # P0-1: Shioaji `Inactive` = not yet acknowledged: keep reserved & locked, never release / review
                return None

            if upd.status == "unknown":
                # Round 2 P2-3: Fail-closed unknown broker updates (e.g. missing TW order_lot) MUST transition to `needs_review` & alert!
                if order.status == "needs_review":
                    return None
                reason_u = upd.message or "券商回傳狀態或單位不明，已轉待人工核對"
                with self.db.atomic():
                    order.status = "needs_review"
                    order.updated_at = now
                    order.note = f"{order.note} | {reason_u}"
                    self.db.save_order(order)
                    self._set_bot_leg_status(order, "unknown")
                ev_u = {
                    "event": "order_needs_review",
                    "order": order.model_dump(),
                    "reason": reason_u,
                }
                self._emit("order_needs_review", ev_u)
                self._push_notifications([ev_u])
                return ev_u

            return None

    def _unknown_group_key(self, order: OrderRecord) -> str:
        et_d = order.submitted_et_date or (order.created_at[:10] if order.created_at else "")
        return f"{order.symbol.upper()}:{order.action}:{order.quantity}:{et_d}"

    def _get_manual_unknown_freeze_keys(self) -> set[str]:
        raw = self.db.get_kv("manual_unknown_freeze_keys")
        if not raw:
            return set()
        try:
            vals = json.loads(raw)
            return {str(v) for v in vals} if isinstance(vals, list) else set()
        except Exception:
            return set()

    def _record_manual_unknown_freeze_key(self, order: OrderRecord) -> None:
        keys = self._get_manual_unknown_freeze_keys()
        keys.add(self._unknown_group_key(order))
        # Bound stored list to last 200 keys
        trimmed = sorted(keys)[-200:]
        self.db.set_kv("manual_unknown_freeze_keys", json.dumps(trimmed))

    def _reconcile_unknown_orders(self, collected: Optional[dict[str, BrokerOrderUpdate]] = None) -> list[dict[str, Any]]:
        """P0-2 / P0-3 / P0-9 / P1-3: Match unlinked pending_submit/unknown orders against broker list_all_trades()
        using global closest-price unambiguous matching. Groups where any sibling was manually resolved
        stay frozen for manual review so a manually-booked fill can NEVER be auto-booked a second time!
        """
        events: list[dict[str, Any]] = []
        bound = {} if collected is None else collected
        freeze_keys = self._get_manual_unknown_freeze_keys()
        unlinked = [
            o for o in self.db.list_open_orders() + [x for x in self.db.list_needs_review_orders() if x.etf_basket_id]
            if o.status in ("pending_submit", "unknown", "needs_review")
            and not o.broker_order_id
            and self._unknown_group_key(o) not in freeze_keys
        ]
        if not unlinked:
            return events

        all_trades = self.broker.list_all_trades()
        if not all_trades:
            return events

        unmatched_trades = []
        for t in all_trades:
            if not t.broker_order_id or (not t.trade_date_ymd and (t.sdk_report or not self._is_paper_broker())):
                continue
            linked = self.db.list_orders_by_broker_id(t.broker_order_id)
            if not any(not t.trade_date_ymd or self._order_et_date(row) in ("", t.trade_date_ymd)
                       for row in linked):
                unmatched_trades.append(t)

        def trade_key(t):
            return (t.broker_order_id, t.trade_date_ymd)

        # Build ALL eligible (order, trade, price_diff) pairs within 1% tolerance
        candidates_by_order: dict[str, list[tuple[float, BrokerOrderUpdate]]] = {}
        candidates_by_trade: dict[tuple[str, str], list[tuple[float, OrderRecord]]] = {}
        all_pairs: list[tuple[float, OrderRecord, BrokerOrderUpdate]] = []
        floors = {o.id: evidence.quantity_floor(self.db, o) for o in unlinked}
        for o in unlinked:
            tol = max(o.limit_price * 0.01, 0.05)
            for t in unmatched_trades:
                if (t.unproven_working or evidence.partial_without_fill(t) or not self._owns_broker_account(t, o)
                        or not evidence.matching_deal_session(o, t, self._order_et_date(o))
                        or not evidence.owns(o, t, unbound=True, fallback_day=self._order_et_date(o),
                                             require_day=bool(floors[o.id]))
                        or decimal_amount(t.exact_filled_qty if t.exact_filled_qty is not None else t.filled_qty)
                        < floors[o.id]):
                    continue
                if t.limit_price is None:
                    diff = tol  # treat missing limit price as weak match
                else:
                    diff = abs(float(t.limit_price) - float(o.limit_price))
                    if diff > tol:
                        continue
                candidates_by_order.setdefault(o.id, []).append((diff, t))
                candidates_by_trade.setdefault(trade_key(t), []).append((diff, o))
                all_pairs.append((diff, o, t))

        # Sort globally by exact price closeness so the true closest match ALWAYS wins first!
        all_pairs.sort(key=lambda x: x[0])
        matched_order_ids: set[str] = set()
        matched_trade_ids: set[tuple[str, str]] = set()

        for diff, o, t in all_pairs:
            if o.id in matched_order_ids or trade_key(t) in matched_trade_ids:
                continue
            if floors[o.id] and (len(candidates_by_order[o.id]) != 1 or len(candidates_by_trade[trade_key(t)]) != 1):
                continue  # Observed executions require an unambiguous match before adopting a broker ID.
            # Reject ambiguous ties: if another unmatched order is equally close (within $0.01) to this trade
            # OR another unmatched trade is equally close (within $0.01) to this order, leave for manual review!
            other_orders_for_t = [
                d for d, oo in candidates_by_trade.get(trade_key(t), [])
                if oo.id != o.id and oo.id not in matched_order_ids and abs(d - diff) <= 0.01
            ]
            other_trades_for_o = [
                d for d, tt in candidates_by_order.get(o.id, [])
                if trade_key(tt) != trade_key(t) and trade_key(tt) not in matched_trade_ids and abs(d - diff) <= 0.01
            ]
            if other_orders_for_t or other_trades_for_o:
                continue

            matched_order_ids.add(o.id)
            matched_trade_ids.add(trade_key(t))
            with self.db.atomic():
                if self.db.get_order_by_id(o.id) != o or any(
                    self._order_et_date(row) in ("", t.trade_date_ymd)
                    for row in self.db.list_orders_by_broker_id(t.broker_order_id)
                ):
                    continue
                if not evidence.account_matches(self.db, o.id, t.account_identity, bind=True):
                    continue
                o.broker_order_id = t.broker_order_id
                # The batch RPC may still fail. A binding proves identity only.
                o.updated_at = utc_now_iso()
                o.note = f"{o.note} | 自動對帳綁定券商單號 {t.broker_order_id}"
                self.db.save_order(o)

            bound[o.id] = t
        if collected is None:
            return self._dispatch_sync_updates(list(bound), bound)
        return events

    def _dispatch_sync_updates(self, order_ids, updates, watch_day=None):
        events = []
        with self._engine_lock:
            for upd, part, missing_time in self._ordered_sync_updates(order_ids, updates):
                oid = upd.broker_order_id
                try:
                    ev = self._process_single_order_update(
                        upd, watch_day=watch_day, fill_slice=part, missing_fill_time=missing_time)
                    if ev:
                        events.append(ev)
                except CorruptRowError as cre:
                    # P1-1: Isolate corrupt bot/ETF row so all healthy orders continue settling!
                    logger.critical(
                        "Corrupt %s row id=%s prevented settling order %s; isolating order to protect account",
                        cre.table,
                        cre.row_id,
                        oid,
                    )
                    if cre.table == "custom_etfs":
                        events.extend(
                            self._report_corrupt_custom_etfs(
                                [{"etf_id": cre.row_id, "ticker": cre.label, "error": str(cre.cause)}]
                            )
                        )
                    elif cre.table == "bots":
                        events.extend(
                            self._report_corrupt_bots(
                                [{"bot_id": cre.row_id, "symbol": cre.label, "status": "corrupt", "error": str(cre.cause)}]
                            )
                        )
                except Exception:
                    logger.exception(
                        "Unexpected error settling order broker_order_id=%s; skipping to avoid blocking other orders",
                        oid,
                    )
        return events

    def _ordered_sync_updates(self, order_ids, updates):
        """Merge executable deal streams across orders before settling either market."""
        reports = [updates[bid] for bid in order_ids if updates.get(bid) is not None]

        advancing = {}
        direct = set()
        for u in reports:
            key = (u.broker_order_id, u.trade_date_ymd)
            if not u.filled_qty:
                continue
            try:
                # A broker callback can change the ledger while the poll is in flight.
                local = self._order_for_update(u)
                if not local or not self._owns_broker_account(u, local) or u.filled_qty <= local.filled_quantity:
                    continue
                _, problem = evidence.check_update(
                    self.db, local, u, paper=self._is_paper_broker(), fallback_day=self._order_et_date(local))
                if problem or not self.db.booked_fills_match(local):
                    continue  # The ordinary handler will quarantine invalid evidence.
                if not u.deals and evidence.direct_avg(local, u) and not u.avg_price_is_fallback and not u.price_is_tentative:
                    direct.add(key)
                    advancing[key] = []
                else:
                    advancing[key] = evidence.fill_slices(local, u)
            except (ArithmeticError, TypeError, ValueError, CorruptRowError):
                logger.warning("Could not reconstruct executions for %s", u.broker_order_id, exc_info=True)
                advancing[key] = []

        guard = False
        need_order = {bid for bid in advancing if bid not in direct}
        if (self.market == "US" and len(advancing) >= 2 and need_order and any(not advancing[bid] for bid in need_order)
                and not self._is_paper_broker()):
            settings = self.db.get_settings()
            guard = settings.monthly_fee_cap_usd > 0 and (
                settings.fee_rate_pct != settings.overflow_fee_rate_pct or settings.overflow_min_fee_usd > 0)

        sliced, ordinary = [], []
        for u in reports:
            key = (u.broker_order_id, u.trade_date_ymd)
            parts = advancing.get(key)
            if parts:
                sliced.extend((u, part, False) for part in parts)
            else:
                ordinary.append((u, None, guard and parts is not None and key in need_order))
        sliced.sort(key=lambda item: item[1].sort_key)
        return sliced + ordinary

    def sync_broker_orders(
        self, *, periodic: bool = False, run_background: bool = True
    ) -> list[dict[str, Any]]:
        """Poll broker API for all open/tentative orders, reconcile unknown orders, and detect DAY rollovers."""
        with self._order_sync_lock:
            self._flush_unsent_rollbacks()
            events: list[dict[str, Any]] = []
            # P2-3: Unified disconnect/recovery alert transition during periodic order sync!
            health_ev = self._report_broker_health_transition()
            if health_ev and health_ev.get("event") in ("broker_unhealthy_alert", "broker_recovered_alert"):
                events.append(health_ev)

            # Rehydrate Paper resting limit orders across server restarts (P1-9: accept BOTH US `PPR-` AND TW `PTW-`!)
            if isinstance(self.broker, PaperBroker):
                for o in self.db.list_open_orders():
                    if o.broker_order_id and (
                        o.broker_order_id.startswith("PPR-") or o.broker_order_id.startswith("PTW-")
                    ):
                        self.broker.restore_resting_order(
                            o.broker_order_id,
                            BrokerOrderRequest(
                                symbol=o.symbol,
                                action=o.action,
                                quantity=o.quantity,
                                limit_price=o.limit_price,
                                order_type=o.order_type,
                                tif=o.tif,
                            ),
                            submitted_et_date=o.effective_et_date or o.submitted_et_date,
                        )

            # 1) Try to bind any unlinked unknown/pending_submit orders via list_all_trades()
            bound: dict[str, BrokerOrderUpdate] = {}
            self._reconcile_unknown_orders(bound)

            # 2) Sync all open + needs_review + tentative-fill-price + recent terminal orders
            watch_day = self.get_market_session().et_date_str
            to_sync = self.db.list_orders_needing_sync(watch_day)
            if not to_sync and not bound:
                self._recover_deferred_sales()
                if run_background:
                    self._resume_pending_baskets()
                self._last_reconciliation["open_orders_count"] = 0
                self._last_reconciliation["needs_review_count"] = len(self.db.list_needs_review_orders())
                return events

            poll_ids = list(dict.fromkeys(
                o.broker_order_id for o in to_sync if o.broker_order_id and o.id not in bound))
            if not poll_ids:
                updates = {}
            elif periodic:
                try:
                    updates = self.broker.sync_open_orders(poll_ids, force=any(
                        o.status == "filled" or o.tentative_fill_price or o.pricing_requires_deals for o in to_sync))
                except TypeError:
                    updates = self.broker.sync_open_orders(poll_ids)
            else:
                updates = self.broker.sync_open_orders(poll_ids)
            # Broker numbers can be reused across trading days.
            reports = [updates[bid] for bid in poll_ids if updates.get(bid) is not None]
            reports.extend(bound.values())
            batch = {(u.broker_order_id, u.trade_date_ymd or ""): u for u in reports}
            events.extend(self._dispatch_sync_updates(list(batch), batch, watch_day))
            self._recover_deferred_sales()
            if run_background:
                events.extend(self._resume_cycle_cancels())

            def observed_report(row):
                return (batch.get((row.broker_order_id, self._order_et_date(row)))
                        or batch.get((row.broker_order_id, "")))

            # 2a) Wave 1 (3): session close-out — DAY/ROD orders still working after the close -> `expired`
            try:
                events.extend(self._run_session_closeout())
            except CorruptRowError:
                raise
            except Exception:
                logger.exception("Session close-out failed; will retry next tick")

            # 2b) P1-4 / P1-7 / P0-2: Exponential-backoff unlimited background retry for stuck `cancel_pending`
            # orders (at most 1 attempt per tick, NEVER permanently gives up, periodic recurring alert!).
            if run_background and not self._is_paper_broker() and self.broker.is_healthy():
                now_utc = self._now_utc()
                kill = self.is_kill_switch_active()
                for o in self.db.list_reserved_orders():
                    force_price = (kill or o.user_cancel_requested) and (
                        self.db.get_kv("price_conflict:" + o.id) == "corroboration")
                    review_cancel = o.status == "needs_review" and (kill or evidence.cancelling(o)) and (
                        self.db.get_kv("unverified_cancel:" + o.id) or self.db.get_kv("identity_conflict:" + o.id)
                        or o.review_kind == "cancel_unverified" or force_price)
                    active_cancel = o.status in ("submitted", "partially_filled") and (
                        kill or o.user_cancel_requested or (o.cancel_attempts and o.next_cancel_retry_at))
                    if o.status != "cancel_pending" and not review_cancel and not active_cancel:
                        continue
                    if (not o.broker_order_id or self._order_session_closed(o) or o.filled_quantity >= o.quantity
                            or o.manually_filled or o.manual_fill_reversed or o.last_fractional_qty is not None
                            or o.pricing_requires_deals):
                        continue
                    upd_c = observed_report(o)
                    if not self._cancel_owned(o, upd_c, force_through_price_conflict=force_price):
                        continue
                    due_iso = o.next_cancel_retry_at
                    should_retry = False
                    if due_iso:
                        try:
                            due_dt = datetime.fromisoformat(due_iso)
                            if due_dt.tzinfo is None:
                                due_dt = due_dt.replace(tzinfo=timezone.utc)
                            should_retry = now_utc >= due_dt
                        except Exception:
                            should_retry = True
                    elif o.updated_at and o.status == "cancel_pending":
                        try:
                            dt_u = datetime.fromisoformat(o.updated_at)
                            if dt_u.tzinfo is None:
                                dt_u = dt_u.replace(tzinfo=timezone.utc)
                            should_retry = (now_utc - dt_u).total_seconds() >= 15.0
                        except Exception:
                            should_retry = True
                    else:
                        should_retry = True

                    if should_retry:
                        with self.db.atomic():
                            if self.db.get_order_by_id(o.id) != o:
                                continue
                            o.cancel_attempts += 1
                            o.next_cancel_retry_at = (now_utc + timedelta(seconds=30)).isoformat()
                            if active_cancel:
                                o.status = "cancel_pending"
                                self._set_bot_leg_status(o, "cancel_pending")
                            self.db.save_order(o)
                        ok_r, msg_r = self._dispatch_cancel(o, upd_c, force_through_price_conflict=force_price)
                        if self.db.get_order_by_id(o.id) != o:
                            continue
                        o.last_cancel_error = None if ok_r else str(msg_r or "撤單重試失敗")[:200]
                        o.next_cancel_retry_at = (
                            (now_utc + timedelta(seconds=30)).isoformat()
                            if ok_r
                            else self._compute_cancel_retry_iso(o.cancel_attempts)
                        )
                        o.updated_at = utc_now_iso()
                        self.db.save_order(o)
                        if not ok_r:
                            ev_cf = self._maybe_emit_cancel_failed_alert(o, str(msg_r or "背景撤單重試失敗"))
                            if ev_cf:
                                events.append(ev_cf)

            # 3) P0-9 & P1-6: Detect missing/expired DAY/ATC/ROD/IOC/FOK orders after trading-day rollover -> `needs_review`!
            if not self._is_paper_broker() and self.broker.is_healthy():
                session = self.get_market_session()
                cur_et = session.et_date_str
                mkt_tz = TW_TZ if self.market == "TW" else ET_TZ
                for o in self.db.list_open_orders():
                    if o.tif not in ("DAY", "ATC", "ROD", "IOC", "FOK"):
                        continue
                    present = observed_report(o) is not None
                    ord_et_chk = o.effective_et_date or o.submitted_et_date or ""
                    # Wave 1 (3): only an ABNORMAL same-session disappearance goes to needs_review
                    vanish_ev = self._detect_intraday_vanish(
                        o, present, bool(ord_et_chk and cur_et and ord_et_chk == cur_et)
                    )
                    if vanish_ev:
                        events.append(vanish_ev)
                        continue
                    if present:
                        continue
                    ord_et = o.effective_et_date or o.submitted_et_date or ""
                    if not ord_et and o.created_at:
                        try:
                            dt = datetime.fromisoformat(o.created_at)
                            if dt.tzinfo is None:
                                dt = dt.replace(tzinfo=timezone.utc)
                            ord_et = dt.astimezone(mkt_tz).date().isoformat()
                        except Exception:
                            ord_et = ""
                    if ord_et and cur_et and cur_et > ord_et:
                        tz_lbl = "台北交易日" if self.market == "TW" else "美東交易日"
                        with self.db.atomic():
                            o.status = "needs_review"
                            o.updated_at = utc_now_iso()
                            o.note = f"{o.note} | {o.tif} 委託已跨{tz_lbl}({ord_et}→{cur_et})且券商查無紀錄，轉待人工核對"
                            self.db.save_order(o)
                            self._set_bot_leg_status(o, "unknown")
                        ev_nr = {
                            "event": "order_needs_review",
                            "order": o.model_dump(),
                            "reason": f"{o.tif} 單跨{tz_lbl}({ord_et}→{cur_et})後券商查無紀錄，已鎖定批次待核對庫存與成交明細",
                        }
                        events.append(ev_nr)
                        self._emit("order_needs_review", ev_nr)

                # An absent prior-day trade is not price evidence. Alert once and keep polling.
                for o_t in self.db.list_orders_needing_sync():
                    if not o_t.tentative_fill_price or o_t.status != "filled":
                        continue
                    if o_t.broker_order_id and observed_report(o_t) is not None:
                        continue
                    ord_et = self._order_et_date(o_t)
                    if ord_et and cur_et and cur_et > ord_et:
                        tz_lbl = "台北交易日" if self.market == "TW" else "美東交易日"
                        ccy_p = "NT$" if self.market == "TW" else "$"
                        if "待核對實際成交均價" in o_t.note:
                            continue
                        o_t.updated_at = utc_now_iso()
                        o_t.note += f" | 跨{tz_lbl}({ord_et}→{cur_et})且券商未再列示成交明細，維持暫列成交價待核對實際成交均價（不自動結案）"
                        with self.db.atomic():
                            self.db.set_kv("deals_gross_pending:" + o_t.id, o_t.updated_at)
                            self.db.save_order(o_t)
                        ev_tf = {
                            "event": "order_needs_review",
                            "order": o_t.model_dump(),
                            "reason": f"委託 {o_t.symbol} ({o_t.broker_order_id or o_t.id}) 跨日後券商未再提供成交明細，為確保帳務精準已保留暫列成交價 {ccy_p}{float(o_t.fill_price or o_t.limit_price):.4f}，請對照對帳單確認",
                        }
                        events.append(ev_tf)
                        self._emit("order_needs_review", ev_tf)
                        self._push_notifications([ev_tf])

            if run_background:
                self._resume_pending_baskets()
            self._last_reconciliation["last_sync_at"] = utc_now_iso()
            self._last_reconciliation["open_orders_count"] = len(self.db.list_open_orders())
            self._last_reconciliation["needs_review_count"] = len(self.db.list_needs_review_orders())
            return events

    def _verify_unfilled_cancel(self, order):
        """Fetch a fresh, date-scoped terminal observation before releasing live cash or shares."""
        oid = order.broker_order_id
        try:
            live = self.broker.sync_open_orders([oid]).get(oid) if oid and self.broker.is_healthy() else None
        except Exception as exc:
            raise ValueError("查詢券商失敗，仍保留圈存。系統會繼續對帳，請稍後再查詢。") from exc
        if (not live or not self.broker.is_healthy() or live.status not in ("cancelled", "rejected")
                or not self._owns_broker_account(live, order) or not live.cancel_conserved()
                or not evidence.matching_deal_session(order, live, self._order_et_date(order))
                or not evidence.owns(order, live, require_day=True, fallback_day=self._order_et_date(order))
                or self._order_for_update(live) != order
                or live.unverified_cancel or live.unproven_working or live.cancel_evidence_conflict
                or live.deal_data_anomaly or live.deal_conflict or live.price_conflict or live.has_fractional_fill
                or live.price_is_tentative or live.unpriced_deals_present or live.deals or live.filled_qty
                or live.exact_filled_qty or live.deals_qty or live.priced_filled_qty
                or live.exact_cum_value or live.exact_cum_gross or live.avg_fill_price or live.exact_avg_fill_price
                or evidence.quantity_floor(self.db, order) or self.db.list_order_fills(order.id)
                or order.tentative_fill_price or order.pricing_requires_deals or order.manual_fill_reversed
                or self.db.get_kv("price_conflict:" + order.id) or self.db.get_kv("identity_conflict:" + order.id)):
            raise ValueError("券商仍有掛單或尚未確認零成交撤銷，仍保留圈存。系統會繼續對帳，請稍後重新查詢。")

    def resolve_review_order(
        self,
        order_id: str,
        action: str = "mark_cancelled",
        note: str = "",
        fill_price: Optional[float] = None,
        filled_quantity: Optional[int] = None,
        fee_usd: Optional[float] = None,
        broker_order_id: Optional[str] = None,
        idempotency_key: Optional[str] = None,
        expected_revision: Optional[dict] = None,
        fee_only: bool = False,
    ) -> dict[str, Any]:
        """Apply and remember one local review against the exact version the operator saw."""
        key = (idempotency_key or "").strip()
        if action not in ("mark_cancelled", "mark_filled"):
            raise ValueError("僅支援 mark_cancelled（確認未成交）或 mark_filled（確認已成交並入帳）")
        if fill_price is not None and (not math.isfinite(fill_price) or fill_price <= 0):
            raise ValueError("人工補登成交必須填入有限且大於 0 的成交均價 (fill_price)")
        if fee_usd is not None and (not math.isfinite(fee_usd) or fee_usd < 0):
            raise ValueError("手續費必須為有限且大於等於 0 的數字")
        digest = review.request_digest(action, order_id, fill_price, filled_quantity, fee_usd, broker_order_id, fee_only, note)
        capture = {"manual_review": True}
        with self._mutation_lock("resolve_review_order"):
            verified = None
            if action == "mark_cancelled" and not self._is_paper_broker():
                verified = self.db.review_target(order_id)
                if key:
                    replay = review.replay_review(self.db, key, verified, digest)
                    if replay:
                        return replay
                # A reversed local entry with a synthetic ID has no broker order
                # to query. It cannot supply a broker-verified cancellation.
                local_reversal = (
                    verified.manual_fill_reversed and verified.status == "needs_review"
                    and verified.broker_order_id == f"MANUAL-{verified.id}"
                    and not evidence.cancelling(verified) and not evidence.quantity_floor(self.db, verified)
                    and not self.db.list_order_fills(verified.id)
                )
                if not local_reversal:
                    self._verify_unfilled_cancel(verified)
            else:
                local_reversal = False
            try:
                with self.db.atomic() as conn:
                    order = self.db.review_target(order_id)
                    if verified is not None and verified != order:
                        raise review.ReviewConflict("核對期間委託已變更，請重新整理後確認。")
                    revision = order.review_revision()
                    if key:
                        replay = review.replay_review(self.db, key, order, digest)
                        if replay:
                            return replay
                    if (expected_revision is not None and expected_revision != revision) or (
                        order.manual_fill_reversed and action == "mark_filled" and (not key or not expected_revision)
                    ):
                        raise review.ReviewConflict("本機補登需要最新委託狀態與新的操作識別碼。請重新整理並確認帳款後再操作。")
                    if fee_only and (action != "mark_filled" or fill_price is not None or fee_usd is None):
                        raise ValueError("單獨修正手續費時請只填入費用，勿同時修改成交價。")
                    qty = filled_quantity if filled_quantity is not None else order.quantity
                    confirm = (order.status == "filled" and order.tentative_fill_price
                               and action == "mark_filled" and qty == order.quantity)
                    if not confirm and order.status not in ("needs_review", "unknown", "pending_submit", "cancel_pending"):
                        raise ValueError(f"委託單狀態為 {order.status}，無需人工結案")
                    suffix = ("：" + note) if note else ""
                    if action == "mark_cancelled":
                        broker_verified = verified is not None and not local_reversal
                        if self.db.get_kv("evidence_pending:" + order.id) and (
                            not broker_verified or not self.db.get_kv("unverified_cancel:" + order.id)
                        ):
                            raise ValueError("券商成交明細仍有衝突。未結案，仍保留圈存。請核對成交價及股數。")
                        if order.last_fractional_qty is not None:
                            order.acknowledged_fractional_qty = max(
                                order.acknowledged_fractional_qty or 0, order.last_fractional_qty,
                            )
                        order.status = "cancelled"
                        self.db.delete_kv("deferred_t1_plan:" + order.id)
                        order.user_cancel_requested = True
                        order.updated_at = utc_now_iso()
                        order.note += " | 人工核對結案，保留已入帳成交並解除剩餘圈存。" + suffix
                        self.db.save_order(order)
                        self._revert_bot_leg_after_cancel(order)
                        if not order.broker_order_id:
                            self._record_manual_unknown_freeze_key(order)
                        self.db.set_kv("review_closed:" + order.id, "1")
                        if broker_verified:
                            self.db.delete_kv("evidence_pending:" + order.id)
                            self.db.delete_kv("unverified_cancel:" + order.id)
                            self.db.set_kv("broker_verified_unfilled_cancel:" + order.id, order.broker_order_id)
                            self._reconcile_unknown_etf_comps()
                        result = {"ok": True, "broker_verified_unfilled": broker_verified,
                                  "order": order.model_dump(context={"review_closed": True})}
                    else:
                        order, result = self._mark_review_fill(
                            conn, order, qty, fill_price, fee_usd, broker_order_id, suffix, capture,
                        )
                        if order.status == "filled":
                            self._resolve_deferred_t1(order)
                    review.remember_review(self.db, key, order, digest, revision, result)
            except InconsistentFill as exc:
                self._quarantine_fill(order, str(exc))
                raise
            if capture.get("reset"):
                self._cancel_old_cycle_open_orders(*capture["reset"])
            if capture.get("correction"):
                self._emit("order_price_corrected", capture["correction"])
            self._emit("order_resolved", result["order"])
            return result

    def _mark_review_fill(self, conn, order, qty, price, fee, broker_id, suffix, capture):
        price_only = order.filled_quantity == order.quantity == qty
        fee_only = price_only and price is None and fee is not None
        if not self.db.booked_fills_match(order):
            raise InconsistentFill("本機成交明細與帳本不符，未執行補登。請核對帳務。")
        if not price_only and (qty <= order.filled_quantity or qty > order.quantity):
            raise ValueError(f"人工補登累計成交股數必須介於 {order.filled_quantity + 1} 與 {order.quantity} 之間")
        if price_only and price is None and fee is None:
            if order.tentative_fill_price or self.db.get_kv("price_conflict:" + order.id):
                raise ValueError("成交價仍有衝突，請先核對正式成交價，再確認本機帳務。")
            order.status = "filled"
            order.updated_at = utc_now_iso()
            order.note += " | 人工核對確認已全數成交結案" + suffix
            self.db.save_order(order)
            self._set_bot_leg_status(order, "filled")
            self.db.set_kv("review_closed:" + order.id, "1")
            return order, {"ok": True, "order": order.model_dump(context={"review_closed": True})}
        if price is None and not fee_only:
            raise ValueError("人工補登成交必須填入有限且大於 0 的成交均價 (fill_price)")
        fp = ledger_number(price if price is not None else order.fill_price or order.limit_price)
        if fp <= 0:
            raise ValueError("成交均價必須大於零，請核對輸入。")
        if not fee_only:
            self._check_review_price(order, price, qty)
        if fee is not None:
            maximum = max(cents(allocate(fp, qty, 10)), 50)
            if fee > maximum:
                raise ValueError(f"手續費 ({self._cur()}{fee:,.2f}) 明顯過高（上限 {self._cur()}{maximum:,.2f}），請核對輸入")
            if cents(fee) < order.booked_fee_usd and not (fee_only or order.tentative_fill_price):
                raise ValueError("累計手續費不得低於先前已入帳手續費，請核對輸入")

        cleaned = (broker_id or "").strip()
        if cleaned:
            existing = self.db.get_order_by_broker_id(cleaned)
            if existing and existing.id != order.id:
                raise ValueError(f"券商委託單號 {cleaned} 已被另一筆委託 ({existing.id}) 使用，禁止重複綁定")
            if order.broker_order_id and order.broker_order_id != cleaned and not order.broker_order_id.startswith("MANUAL-"):
                raise ValueError("此委託已綁定其他券商單號，禁止覆寫")
        if not order.broker_order_id or cleaned:
            unbound = not order.broker_order_id
            order.broker_order_id = cleaned or f"MANUAL-{order.id}"
            self.db.save_order(order)
            if unbound:
                self._record_manual_unknown_freeze_key(order)

        self._materialize_opening_fill(order)
        pre = review.order_snapshot(order)
        pre_owner = review.owner_snapshot(self.db, order)
        pools = self.db.get_pools()
        manual = not order.bot_id or order.leg_type == "spot"
        pnl = self.db.get_total_manual_realized_pnl_usd() if manual else 0
        ledger_start = conn.execute("SELECT COALESCE(MAX(rowid),0) FROM cashflow_ledger").fetchone()[0]
        snap = {
            "version": 3, "manual_fill_price": fp, "price_only_manual": price_only, "fee_only_manual": fee_only,
            "pre_order": pre, "pre_order_fills": review.execution_snapshot(self.db, order.id),
            "pre_manual_avg_cost": (pre_owner["manual_pos_json"] or {}).get("avg_cost", 0),
            "pre_kv": {}, "pre_kv_updated_at": {},
        }
        if self.market == "US":
            snap["us_fee_settings"] = self.db.get_settings().us_fee_settings()
            snap.update(pre_downstream={}, post_downstream={})
        for prefix in (*evidence.EVIDENCE_KEYS, "unverified_fill_time:"):
            key = prefix + order.id
            saved = conn.execute("SELECT value,updated_at FROM kv_store WHERE key=?", (key,)).fetchone()
            snap["pre_kv"][key] = saved[0] if saved else None
            if saved:
                snap["pre_kv_updated_at"][key] = saved[1]
        if price_only:
            capture["correction"] = self._apply_tentative_price_correction(
                order, fp, fee_override=fee, fee_only=fee_only, capture=capture,
            )
            fresh = order
            fresh.status = "filled"
            fresh.note += (" | 已補登手續費，成交價仍為暫估，將自動同步券商正式成交價。"
                           if fee_only and fresh.tentative_fill_price else " | 已人工核對成交與費用。") + suffix
            self.db.save_order(fresh)
            self._set_bot_leg_status(fresh, "filled")
        else:
            upd = BrokerOrderUpdate(
                broker_order_id=order.broker_order_id, symbol=order.symbol, action=order.action,
                status="filled" if qty == order.quantity else "cancelled", order_qty=order.quantity,
                filled_qty=qty, avg_fill_price=fp, limit_price=order.limit_price,
                deals_qty=qty, message="人工核對補登成交" + suffix,
            )
            capture["target_order_id"] = order.id
            event = self._process_single_order_update(upd, manual_fee_override=fee, capture_deltas=capture)
            fresh = self.db.get_order_by_id(order.id)
            if not fresh or fresh.filled_quantity != qty:
                raise InconsistentFill("人工補登入帳失敗，未產生新的成交增量，請檢查委託單狀態")
        fresh.fee_manually_verified = pre["fee_manually_verified"] or fee is not None
        fresh.manually_filled = True
        fresh.manual_fill_reversed = False
        if pre["last_fractional_qty"] is not None or pre["acknowledged_fractional_qty"] is not None:
            fresh.acknowledged_fractional_qty = max(pre["last_fractional_qty"] or 0, pre["acknowledged_fractional_qty"] or 0)
            fresh.last_fractional_qty = pre["last_fractional_qty"]
        self.db.delete_kv("evidence_pending:" + fresh.id)
        if not fee_only:
            for prefix in evidence.EVIDENCE_KEYS:
                self.db.delete_kv(prefix + fresh.id)
        post_pools = self.db.get_pools()
        post_owner = review.owner_snapshot(self.db, fresh)
        for key, obj in pre_owner.items():
            snap["pre_" + key] = obj
            snap["post_" + key] = post_owner[key]
        flows = [json.loads(r[0]) for r in conn.execute(
            "SELECT data FROM cashflow_ledger WHERE rowid>? ORDER BY rowid", (ledger_start,),
        )]
        snap.update(
            marked_at=utc_now_iso(), post_order=review.order_snapshot(fresh),
            post_order_fills=review.execution_snapshot(self.db, fresh.id),
            delta_qty=fresh.filled_quantity - pre["filled_quantity"],
            delta_gross_usd=cents(fresh.notional_usd, -pre["booked_notional_usd"]),
            delta_fee_usd=cents(fresh.booked_fee_usd, -pre["booked_fee_usd"]),
            delta_realized_profit_usd=cents(fresh.booked_realized_profit_usd, -pre["booked_realized_profit_usd"]),
            delta_skimmed_profit_usd=cents(fresh.booked_skimmed_profit_usd, -pre["booked_skimmed_profit_usd"]),
            delta_broker_cash_usd=cents(post_pools.broker_cash_usd, -pools.broker_cash_usd),
            delta_skimmed_pool_usd=cents(post_pools.skimmed_cash_pool_usd, -pools.skimmed_cash_pool_usd),
            delta_manual_realized_pnl_usd=cents(self.db.get_total_manual_realized_pnl_usd(), -pnl) if manual else 0,
            affected_sell_orders=capture.get("affected_sell_orders", []),
            pre_sales=capture.get("pre_sales", {}), post_sales=capture.get("post_sales", {}),
            recorded_cashflows=flows, correction_cashflows=flows if price_only else [],
        )
        if not price_only:
            execution = snap["post_order_fills"][-1]
            snap["execution_gross"] = execution["notional_usd"]
            snap["execution_fee"] = execution["fee_usd"]
        review.capture_principal(fresh, snap)
        if "fee_schedule" in capture:
            self._cascade_us_fees(fresh.id, *capture["fee_schedule"], snapshot=snap)
        fresh.manual_fill_snapshot_json = json.dumps(snap, ensure_ascii=False)
        self.db.save_order(fresh)
        result = {"ok": True, "order": fresh.model_dump()}
        if not price_only:
            result["event"] = event
        return fresh, result

    def _check_review_price(self, order, fp, qty):
        if order.order_type == "LMT" and order.limit_price > 0:
            lmt = order.limit_price
            if not within_limit(order, fp, qty):
                side = "買單成交均價不得高於" if order.action == "BUY" else "賣單成交均價不得低於"
                raise InconsistentFill(f"限價{side}原委託限價 ({self._cur()}{lmt:.4f})，請檢查是否輸入錯誤")
            if fp < ledger_number(lmt, 1, 2) or fp > ledger_number(lmt, 3, 2):
                raise ValueError(f"補登成交均價 ({self._cur()}{fp:.2f}) 偏離原限價逾 50%，疑似小數點輸入錯誤，已拒絕")
            if qty > order.filled_quantity and not order.tentative_fill_price:
                qty_delta = qty - order.filled_quantity
                value_delta = allocate(fp, qty, 1, 4) - decimal_amount(order.cum_filled_value_usd)
                if value_delta <= 0 or not within_limit(order, ledger_number(value_delta, 1, qty_delta), qty_delta, value_delta):
                    raise InconsistentFill("新增成交價格與原限價不符，請核對成交明細。")
        else:
            ref = order.limit_price or self.broker.get_quote(order.symbol).price
            if ref > 0 and not ref * 0.5 <= fp <= ref * 1.5:
                raise ValueError(f"市價補登成交均價 ({self._cur()}{fp:.2f}) 偏離參考價 ({self._cur()}{ref:.2f}) 逾 50%，請核對後再試")

    def reverse_manual_fill(
        self, order_id: str, note: str = "", expected_revision: Optional[dict] = None,
    ) -> dict[str, Any]:
        """P1-1 / P1-2 / P1-3 / P2-1 / P2-2: Strict atomic snapshot reversal for a mistakenly entered manual fill.
        - Refuses reversal if the order received ANY subsequent broker fills or price corrections (P1-1),
          or if the bot/manual position has diverged via subsequent trades (no fragile incremental fallback!).
        - Reverses ONLY the isolated per-order cash/skimmed/PnL deltas captured inside the original fill tx (P1-3).
        - Restores ONLY dynamic position/cycle/leg state on bots — NEVER overwrites user config edits
          (`execution_mode`, `name`, `skim_ratio_pct`, `is_paused`, etc.) (P1-2, P2-1).
        - Sanitizes restored `tranches`/`tp_tiers` so any cancelled/terminal `staged_order_id` is reset to
          `waiting`/`armed` instead of resurrecting dead locks (P2-2).
        """
        with self._mutation_lock("reverse_manual_fill"):
            order = self.db.review_target(order_id)
            revision = order.review_revision()
            if expected_revision != revision:
                raise review.ReviewConflict("委託核對版本已變更或缺失，未沖銷。請重新整理並確認最新成交。")
            if order.manual_fill_reversed:
                raise review.ReviewConflict("此筆人工補登成交已執行過沖銷，不可重複沖銷")
            if not order.manually_filled:
                raise ValueError("此委託並非人工補登成交，禁止執行人工沖銷")
            if not order.manual_fill_snapshot_json:
                raise ValueError("缺少補登前快照資料，無法安全自動沖銷，請人工核對帳本")

            try:
                snap = json.loads(order.manual_fill_snapshot_json)
                review.validate_reversal(order, snap)
            except (KeyError, TypeError, AttributeError, json.JSONDecodeError) as exc:
                raise ValueError(review.INCOMPLETE) from exc
            pre_order = snap["pre_order"]
            delta_qty = snap["delta_qty"]
            delta_gross = round(float(snap.get("delta_gross_usd", 0.0)), 2)
            delta_fee = round(float(snap.get("delta_fee_usd", 0.0)), 2)
            delta_realized = round(float(snap.get("delta_realized_profit_usd", 0.0)), 2)
            delta_skimmed = round(float(snap.get("delta_skimmed_profit_usd", 0.0)), 2)
            delta_broker_cash = round(float(snap.get("delta_broker_cash_usd", 0.0)), 2)
            delta_skimmed_pool = round(float(snap.get("delta_skimmed_pool_usd", 0.0)), 2)
            delta_manual_pnl = round(float(snap.get("delta_manual_realized_pnl_usd", 0.0)), 2)
            manual_fp = float(snap.get("manual_fill_price") or order.fill_price or order.limit_price)
            now = utc_now_iso()

            with self.db.atomic() as conn:
                if self.db.review_target(order.id).review_revision() != revision:
                    raise review.ReviewConflict(review.STALE)
                review.check_spot_reservations(self.db, conn, order, snap)
                changes = review.reversal_fee_schedule(self.db, order, snap) if self.market == "US" else {}
                # Undo the downstream fee deltas before comparing the owner's pre-cascade snapshot.
                if "post_downstream" in snap or "pre_downstream" in snap:
                    review.restore_downstream(self.db, conn, snap, now, note)
                recorded = "recorded_cashflows" in snap
                extra_qty = extra_gross = extra_fee = 0
                if recorded:
                    extra_qty, extra_gross, extra_fee = review.reverse_cashflows(self.db, conn, order, snap, now, note)
                review.reverse_related_sales(self.db, order, snap)
                delta_manual_pnl = cents(delta_manual_pnl, -review.restore_manual_sales(self.db, conn, snap, now))
                review.restore_executions(self.db, conn, order, snap)
                pools = self.db.get_pools()
                review.undo_pool_delta(pools, delta_broker_cash, delta_skimmed_pool)

                if order.leg_type == "custom_etf" and order.bot_id:
                    etf = self.db.get_custom_etf(order.bot_id)
                    if not etf:
                        raise ValueError("對應自組 ETF 已不存在，無法自動沖銷")
                    pre_etf_json = snap.get("pre_etf_json")
                    post_etf_json = snap.get("post_etf_json")
                    if not pre_etf_json or not post_etf_json:
                        raise ValueError("缺少自組 ETF 補登快照，禁止自動沖銷，請人工核對持倉與帳本")
                    marked_at = str(snap.get("marked_at") or "")
                    sym_rev = order.symbol.upper().strip()
                    later_etf_orders = conn.execute(
                        "SELECT COUNT(*) FROM orders WHERE bot_id=? AND symbol=? AND id<>? AND created_at>=?"
                        " AND json_extract(data, '$.leg_type')='custom_etf'", (etf.id, sym_rev, order.id, marked_at),
                    ).fetchone()[0]
                    if later_etf_orders:
                        raise ValueError(
                            f"自組 ETF {etf.ticker} 成分股 {sym_rev} 在人工補登後已有 {later_etf_orders} 筆後續委託，禁止自動沖銷"
                        )
                    pre_etf = CustomETF.model_validate(pre_etf_json)
                    post_etf = CustomETF.model_validate(post_etf_json)
                    cur_c = next((c for c in etf.constituents if c.symbol == sym_rev), None)
                    post_c = next((c for c in post_etf.constituents if c.symbol == sym_rev), None)
                    pre_c = next((c for c in pre_etf.constituents if c.symbol == sym_rev), None)
                    if (
                        cur_c is None
                        or post_c is None
                        or cur_c.shares != post_c.shares
                        or cur_c.total_cost_basis != post_c.total_cost_basis
                        or cur_c.realized_pnl_usd != post_c.realized_pnl_usd
                        or cur_c.avg_cost != post_c.avg_cost or cur_c.pure_cost != post_c.pure_cost
                        or cur_c.fees_paid_usd != post_c.fees_paid_usd
                    ):
                        raise ValueError(
                            f"自組 ETF {etf.ticker} 成分股 {sym_rev} 持倉與補登後快照不一致，禁止自動沖銷"
                        )
                    if pre_c is not None:
                        cur_c.shares = pre_c.shares
                        cur_c.avg_cost = pre_c.avg_cost
                        cur_c.pure_cost = pre_c.pure_cost
                        cur_c.total_cost_basis = pre_c.total_cost_basis
                        cur_c.realized_pnl_usd = pre_c.realized_pnl_usd
                        cur_c.fees_paid_usd = pre_c.fees_paid_usd
                    else:
                        cur_c.shares = 0
                        cur_c.avg_cost = 0.0
                        cur_c.pure_cost = 0
                        cur_c.total_cost_basis = 0.0
                        cur_c.realized_pnl_usd = 0.0
                        cur_c.fees_paid_usd = 0.0
                    etf.realized_pnl_usd = round(etf.realized_pnl_usd - delta_realized, 2)
                    etf.fees_paid_usd = cents(etf.fees_paid_usd, -delta_fee, extra_fee)
                    if etf.fees_paid_usd < 0:
                        raise ValueError(review.INCOMPLETE)
                    self.db.save_custom_etf(etf)
                    if order.action == "SELL" and not recorded:
                        self.db.save_ledger_entry(
                            CashflowEntry(
                                id=f"cf-{uuid.uuid4().hex[:8]}",
                                bot_id=etf.id,
                                bot_name=f"自組ETF {etf.ticker}",
                                symbol=sym_rev,
                                cycle_count=1,
                                tier_label=f"自組ETF人工補登沖銷{('：' + note) if note else ''}",
                                shares_sold=-delta_qty,
                                avg_cost=cur_c.avg_cost,
                                sell_price=manual_fp,
                                gross_proceeds_usd=-delta_gross,
                                fee_usd=-delta_fee,
                                realized_profit_usd=-delta_realized,
                                principal_returned_usd=0.0,
                                profit_skimmed_usd=0.0,
                                profit_compounded_usd=-delta_realized,
                                created_at=now,
                            )
                        )
                elif order.bot_id and order.leg_type != "spot":
                    bot = self.db.get_bot(order.bot_id)
                    if not bot:
                        raise ValueError("對應機器人已不存在，無法自動沖銷")
                    pre_bot_json = snap.get("pre_bot_json")
                    post_bot_json = snap.get("post_bot_json")
                    if not pre_bot_json or not post_bot_json:
                        raise ValueError("缺少機器人補登快照，禁止自動沖銷，請人工核對持倉與帳本")

                    # Strict unchanged trading-state guard (no fragile incremental fallback!):
                    marked_at = str(snap.get("marked_at") or "")
                    later_bot_orders = conn.execute(
                        "SELECT COUNT(*) FROM orders WHERE bot_id=? AND id<>? AND created_at>=?",
                        (bot.id, order.id, marked_at),
                    ).fetchone()[0]
                    diffs: list[str] = []
                    if later_bot_orders:
                        diffs.append(f"已新增 {later_bot_orders} 筆後續委託")
                    if bot.cycle_count != post_bot_json.get("cycle_count"):
                        diffs.append("輪次已變更")
                    if bot.avg_cost != post_bot_json.get("avg_cost") or bot.pure_cost != post_bot_json.get("pure_cost"):
                        diffs.append("持倉本金或均價已變更")
                    if bot.custom_etf_id:
                        fields = ("symbol", "shares", "pure_cost", "avg_cost", "total_cost_basis", "fees_paid_usd", "realized_pnl_usd")
                        if ([tuple(getattr(c, k) for k in fields) for c in bot.etf_constituents] !=
                                [tuple(c.get(k) for k in fields) for c in post_bot_json["etf_constituents"]]):
                            diffs.append("成分股持倉已變更")
                    if bot.total_shares != post_bot_json.get("total_shares"):
                        diffs.append("持股股數已變更")
                    if abs(float(bot.total_cost_basis) - float(post_bot_json.get("total_cost_basis", 0.0))) > 0:
                        diffs.append("持倉總成本已變更")
                    if abs(float(bot.realized_profit_usd) - float(post_bot_json.get("realized_profit_usd", 0.0))) > 0:
                        diffs.append("已實現損益已變更")
                    if abs(float(bot.skimmed_profit_usd) - float(post_bot_json.get("skimmed_profit_usd", 0.0))) > 0:
                        diffs.append("抽離利潤已變更")
                    if abs(float(bot.fees_paid_usd) - float(post_bot_json.get("fees_paid_usd", 0.0))) > 0:
                        diffs.append("累計手續費已變更")
                    rolled_cycle = int(pre_bot_json.get("cycle_count", 0)) != int(
                        post_bot_json.get("cycle_count", 0)
                    )
                    ref_high_changed = (not rolled_cycle) and (
                        abs(float(bot.reference_high) - float(post_bot_json.get("reference_high", 0.0)))
                        >= 0.01
                    )
                    if (
                        abs(float(bot.budget_usd) - float(post_bot_json.get("budget_usd", 0.0))) >= 0.02
                        or list(bot.tranche_weights) != list(post_bot_json.get("tranche_weights", []))
                        or list(bot.buy_drops_pct) != list(post_bot_json.get("buy_drops_pct", []))
                        or bot.anchor_mode != post_bot_json.get("anchor_mode")
                        or ref_high_changed
                    ):
                        diffs.append("網格預算、錨點或買進批次設定已修改")
                    cur_tr = [(t.index, t.status, t.filled_shares, t.staged_order_id) for t in bot.tranches]
                    post_tr = [
                        (t["index"], t["status"], t["filled_shares"], t.get("staged_order_id"))
                        for t in post_bot_json.get("tranches", [])
                    ]
                    cur_tp = [(t.tier, t.status, t.filled_shares, t.staged_order_id) for t in bot.tp_tiers]
                    post_tp = [
                        (t["tier"], t["status"], t["filled_shares"], t.get("staged_order_id"))
                        for t in post_bot_json.get("tp_tiers", [])
                    ]
                    if cur_tr != post_tr or cur_tp != post_tp:
                        diffs.append("批次或停利階層狀態已變動")

                    if diffs:
                        raise ValueError(
                            f"機器人在人工補登後已有後續異動（{'、'.join(diffs)}），禁止自動沖銷，請人工核對持倉與帳本"
                        )

                    # P1-2: Restore dynamic position/cycle/leg state AND system-mutated rollover anchor fields
                    # (`anchor_mode`, `reference_high`, `buy_drops_pct`) while NEVER overwriting user config edits!
                    pre_bot = BotConfig.model_validate(pre_bot_json)
                    bot.cycle_count = pre_bot.cycle_count
                    bot.anchor_mode = pre_bot.anchor_mode
                    bot.reference_high = pre_bot.reference_high
                    bot.buy_drops_pct = list(pre_bot.buy_drops_pct)
                    bot.t1_anchor_price = pre_bot.t1_anchor_price
                    bot.total_shares = pre_bot.total_shares
                    bot.avg_cost = pre_bot.avg_cost
                    bot.pure_cost = pre_bot.pure_cost
                    bot.total_cost_basis = pre_bot.total_cost_basis
                    bot.trailing_high_price = pre_bot.trailing_high_price
                    bot.trailing_armed = pre_bot.trailing_armed
                    bot.realized_profit_usd = pre_bot.realized_profit_usd
                    bot.skimmed_profit_usd = pre_bot.skimmed_profit_usd
                    bot.fees_paid_usd = pre_bot.fees_paid_usd
                    if (
                        bot.consecutive_rejects == post_bot_json.get("consecutive_rejects", 0)
                        and bot.reject_backoff_until == post_bot_json.get("reject_backoff_until")
                        and bot.last_reject_reason == post_bot_json.get("last_reject_reason", "")
                    ):
                        bot.consecutive_rejects = pre_bot.consecutive_rejects
                        bot.reject_backoff_until = pre_bot.reject_backoff_until
                        bot.last_reject_reason = pre_bot.last_reject_reason
                    bot.tranches = pre_bot.tranches
                    bot.tp_tiers = pre_bot.tp_tiers
                    if bot.custom_etf_id:
                        # Holdings come back from the snapshot; target weights stay whatever the ETF says today
                        live_w = {c.symbol: c.target_weight_pct for c in bot.etf_constituents}
                        bot.etf_constituents = [
                            c.model_copy(update={"target_weight_pct": live_w.get(c.symbol, 0.0)})
                            for c in pre_bot.etf_constituents
                        ]

                    # P1-1 / P2-2: Sanitize restored staged_order_ids using RESERVED_ORDER_STATUSES (includes
                    # `needs_review`!) so cancelled/terminal orders are cleared while `needs_review` orders STAY locked!
                    rev_ids = {x for x in (order.id, order.broker_order_id) if x}
                    for tr in bot.tranches:
                        sid = tr.staged_order_id
                        if sid and sid in rev_ids:
                            tr.status = "unknown"
                            continue
                        if sid:
                            linked = self.db.get_order_by_id(sid) or self.db.get_order_by_broker_id(sid)
                            if linked is None or linked.status not in RESERVED_ORDER_STATUSES:
                                tr.staged_order_id = None
                                tr.staged_at = None
                                if tr.status in ("staged", "submitted", "cancel_pending", "unknown"):
                                    tr.status = (
                                        "filled"
                                        if (
                                            linked is not None
                                            and linked.status == "filled"
                                            and tr.planned_shares > 0
                                            and tr.filled_shares >= tr.planned_shares
                                        )
                                        else "waiting"
                                    )
                            elif linked.status == "cancel_pending":
                                tr.status = "cancel_pending"
                            elif linked.status in ("unknown", "needs_review"):
                                tr.status = "unknown"
                        elif tr.status in ("staged", "submitted", "cancel_pending"):
                            tr.status = "waiting"

                    for tp in bot.tp_tiers:
                        sid = tp.staged_order_id
                        if sid and sid in rev_ids:
                            tp.status = "unknown"
                            continue
                        if sid:
                            linked = self.db.get_order_by_id(sid) or self.db.get_order_by_broker_id(sid)
                            if linked is None or linked.status not in RESERVED_ORDER_STATUSES:
                                tp.staged_order_id = None
                                tp.staged_at = None
                                if tp.status in ("staged", "submitted", "cancel_pending", "unknown"):
                                    tp.status = (
                                        "armed"
                                        if (
                                            tp.tier == 3
                                            and bot.trailing_armed
                                            and tp.planned_shares > tp.filled_shares
                                        )
                                        else "waiting"
                                    )
                            elif linked.status == "cancel_pending":
                                tp.status = "cancel_pending"
                            elif linked.status in ("unknown", "needs_review"):
                                tp.status = "unknown"
                        elif tp.status in ("staged", "submitted", "cancel_pending"):
                            tp.status = (
                                "armed"
                                if (tp.tier == 3 and bot.trailing_armed and tp.planned_shares > tp.filled_shares)
                                else "waiting"
                            )

                    # If user edited TP percentages after mark_filled, refresh TP tier target prices with user's current config!
                    if bot.custom_etf_id:
                        self._rebuild_etf_tiers(bot)
                    elif bot.strategy_type == "wide_grid" and (
                        float(bot.tp1_pct) != float(pre_bot.tp1_pct)
                        or float(bot.tp2_pct) != float(pre_bot.tp2_pct)
                        or float(bot.trailing_stop_pct) != float(pre_bot.trailing_stop_pct)
                    ):
                        bot.tp_tiers = compute_tp_tiers(
                            total_shares=bot.total_shares,
                            avg_cost=bot.avg_cost,
                            tp1_pct=bot.tp1_pct,
                            tp2_pct=bot.tp2_pct,
                            trailing_stop_pct=bot.trailing_stop_pct,
                            trailing_high_price=bot.trailing_high_price,
                            trailing_armed=bot.trailing_armed,
                            existing_tiers=bot.tp_tiers if bot.total_shares > 0 else None,
                            market=self.market,
                            symbol=bot.symbol,
                        )

                    # P2-1: Always derive active status from LIVE `bot.is_paused` (never re-pause a resumed bot!).
                    bot.status = "paused" if bot.is_paused else self._derive_active_bot_status(bot)
                    bot.updated_at = now
                    self.db.save_bot(bot)

                    # Always append compensating CashflowEntry on bot SELL reversal so ledger totals reconcile!
                    if order.action == "SELL" and not recorded:
                        self.db.save_ledger_entry(
                            CashflowEntry(
                                id=f"cf-{uuid.uuid4().hex[:8]}",
                                bot_id=bot.id,
                                bot_name=bot.name,
                                symbol=bot.symbol,
                                cycle_count=order.cycle_count or bot.cycle_count,
                                tier_label=f"人工補登沖銷{('：' + note) if note else ''}",
                                shares_sold=-delta_qty,
                                avg_cost=bot.avg_cost,
                                sell_price=manual_fp,
                                gross_proceeds_usd=-delta_gross,
                                fee_usd=-delta_fee,
                                realized_profit_usd=-delta_realized,
                                principal_returned_usd=0.0,
                                profit_skimmed_usd=-delta_skimmed,
                                profit_compounded_usd=-round(delta_realized - delta_skimmed, 2),
                                created_at=now,
                            )
                        )
                else:
                    pos = self.db.get_manual_position(order.symbol)
                    pre_pos_json = snap.get("pre_manual_pos_json")
                    post_pos_json = snap.get("post_manual_pos_json")
                    pre_avg_cost = float(snap.get("pre_manual_avg_cost") or 0.0)
                    cur_pos_matches_post = (
                        (pos is None and post_pos_json is None)
                        or (
                            pos is not None
                            and post_pos_json is not None
                            and pos.shares == post_pos_json.get("shares")
                            and pos.total_cost_basis == post_pos_json.get("total_cost_basis")
                            and pos.realized_pnl_usd == post_pos_json.get("realized_pnl_usd")
                            and pos.pure_cost == post_pos_json.get("pure_cost")
                            and pos.avg_cost == post_pos_json.get("avg_cost")
                        )
                    )
                    if not cur_pos_matches_post:
                        raise ValueError(
                            "手動現股持倉在人工補登後已有後續成交異動，禁止自動沖銷，請人工核對庫存與帳本"
                        )
                    if pre_pos_json is None:
                        self.db.delete_manual_position(order.symbol)
                    else:
                        restored_pos = ManualPosition.model_validate(pre_pos_json)
                        restored_pos.updated_at = now
                        self.db.save_manual_position(restored_pos)
                    if (order.action == "SELL" and delta_qty) or delta_manual_pnl:
                        self.db.save_manual_realized_pnl(ManualRealizedPnLEntry(
                            id=f"mpnl-{uuid.uuid4().hex[:8]}", order_id=order.id, symbol=order.symbol,
                            shares_sold=extra_qty - delta_qty if order.action == "SELL" else 0,
                            avg_cost=pre_avg_cost if pre_avg_cost > 0 else manual_fp,
                            sell_price=manual_fp if order.action == "SELL" else 0,
                            gross_proceeds_usd=cents(extra_gross, -delta_gross) if order.action == "SELL" else 0,
                            fee_usd=cents(extra_fee, -delta_fee) if order.action == "SELL" else 0,
                            realized_pnl_usd=-delta_manual_pnl, created_at=now,
                        ))

                for prefix in (*evidence.EVIDENCE_KEYS, "unverified_fill_time:"):
                    key = prefix + order.id
                    if key in snap.get("pre_kv", {}):
                        value = snap["pre_kv"][key]
                        if value is None:
                            self.db.delete_kv(key)
                        else:
                            self.db.set_kv(key, value)
                order.tentative_fill_price = pre_order.get("tentative_fill_price", False)
                order.pricing_requires_deals = pre_order.get("pricing_requires_deals", False)
                order.review_kind = pre_order.get("review_kind")
                order.filled_quantity = int(pre_order["filled_quantity"])
                order.cum_filled_value_usd = float(pre_order["cum_filled_value_usd"])
                order.booked_fee_usd = float(pre_order["booked_fee_usd"])
                order.fee_manually_verified = pre_order.get("fee_manually_verified", False) is True
                order.booked_realized_profit_usd = float(pre_order["booked_realized_profit_usd"])
                order.booked_skimmed_profit_usd = float(pre_order["booked_skimmed_profit_usd"])
                order.fill_price = pre_order["fill_price"]
                order.notional_usd = float(pre_order["notional_usd"])
                order.fee_usd = float(pre_order["fee_usd"])
                order.manually_filled = False
                order.manual_fill_reversed = True
                order.manual_fill_snapshot_json = None
                order.last_fractional_qty = pre_order.get("last_fractional_qty")
                order.acknowledged_fractional_qty = pre_order.get("acknowledged_fractional_qty")
                order.status = ("filled" if delta_qty == 0 and pre_order.get("status") == "filled" else "needs_review")
                if not self.db.booked_fills_match(order):
                    raise ValueError("成交明細結構或金額與還原快照不符，未沖銷。請核對成交明細與帳本。")
                review.tombstone_review(self.db, order.id, revision, now)
                order.updated_at = now
                order.note = f"{order.note} | 已執行人工補登沖銷(-{delta_qty}股){('：' + note) if note else ''}"
                self.db.save_order(order)
                self.db.save_pools(pools)
                for oid, (fee, slices) in changes.items():
                    downstream = self.db.get_order_by_id(oid)
                    self._apply_tentative_price_correction(
                        downstream, downstream.fill_price, fee_override=fee, slice_fees=slices,
                        fee_only=True, capture={})
                if changes:
                    pools = self.db.get_pools()
                if order.etf_basket_id:
                    self._refresh_etf_bot(order.bot_id)

            self._emit("order_resolved", order.model_dump())
            return {
                "ok": True,
                "order": order.model_dump(),
                "pools": pools.model_dump(),
            }

    def reconcile_positions(self) -> dict[str, Any]:
        """Reconcile BOTH share holdings AND USD settlement cash against broker API (fail-closed currency guard!)."""
        with self._engine_lock:
            now = utc_now_iso()
            # Invalidate the preceding result even if local ledger reads or the broker fail.
            self._last_reconciliation = {"status": "unavailable", "positions_verified": False, "last_sync_at": now}
            settings = self.db.get_settings()
            pools = self.db.get_pools()
            open_orders = self.db.list_open_orders()
            try:
                broker_positions = self.broker.list_positions()
            except Exception:
                broker_positions = None
            broker_positions_ok = broker_positions is not None
            sim_cash = self._uses_simulated_cash()
            balance_generation = self._bal_cache_gen
            try:
                broker_balance = None if sim_cash else self.broker.get_account_balance()
            except Exception:
                broker_balance = None
            # Strictly reject mismatched currency balances (US requires USD; TW requires TWD)!
            if broker_balance is not None and (broker_balance.currency or "").upper() != self.currency:
                logger.warning(
                    "Ignoring mismatched broker balance currency=%r (expected %s) during reconciliation",
                    broker_balance.currency,
                    self.currency,
                )
                broker_balance = None

            if broker_positions is None and broker_balance is None:
                is_paper = self._is_paper_broker()
                st = "paper_simulated" if is_paper else "unavailable"
                msg = (
                    "模擬盤本機撮合，免外部券商對帳"
                    if is_paper
                    else f"尚未連線至券商 API 或目前帳戶未提供庫存／{self.currency} 餘額查詢"
                )
                self._last_reconciliation = {
                    "status": st,
                    "positions_verified": False,
                    "last_sync_at": now,
                    "open_orders_count": len(open_orders),
                    "mismatches": [],
                    "cash": {
                        "supported": False,
                        "status": st,
                        "currency": self.currency,
                        "local_broker_cash_usd": round(pools.broker_cash_usd, 2),
                        "local_skimmed_pool_usd": round(pools.skimmed_cash_pool_usd, 2),
                        "local_expected_broker_usd": round(
                            pools.broker_cash_usd + pools.skimmed_cash_pool_usd, 2
                        ),
                        "local_reserved_buy_usd": self._get_staged_buy_reserved_usd(),
                        "broker_available_cash_usd": None,
                        "broker_total_cash_usd": None,
                        "pending_settlement_usd": 0.0,
                        "diff_usd": 0.0,
                        "tolerance_usd": float(settings.cash_reconcile_tolerance_usd),
                        "auto_synced": False,
                        "message": msg,
                    },
                    "message": msg,
                }
                return self._last_reconciliation

            # 1) Holdings / Positions reconciliation
            mismatches: list[dict[str, Any]] = []
            pos_checked_count = 0
            if broker_positions is not None:
                local_shares: dict[str, int] = {}
                valid_bots_rec, corrupt_bots_rec = self.db.list_bots_safe()
                self._report_corrupt_bots(corrupt_bots_rec)
                for b in valid_bots_rec:
                    if b.custom_etf_id:
                        for c_b in b.etf_constituents:
                            if c_b.shares > 0:
                                local_shares[c_b.symbol] = local_shares.get(c_b.symbol, 0) + c_b.shares
                    elif b.total_shares > 0:
                        local_shares[b.symbol] = local_shares.get(b.symbol, 0) + b.total_shares
                valid_manual_rec, corrupt_manual_rec = self.db.list_manual_positions_safe()
                self._report_corrupt_manual_positions(corrupt_manual_rec)
                for mp in valid_manual_rec:
                    if mp.shares > 0:
                        local_shares[mp.symbol] = local_shares.get(mp.symbol, 0) + mp.shares
                valid_etfs_rec, corrupt_etfs_rec = self.db.list_custom_etfs_safe()
                self._report_corrupt_custom_etfs(corrupt_etfs_rec)
                for etf_r in valid_etfs_rec:
                    for c_r in etf_r.constituents:
                        if c_r.shares > 0:
                            local_shares[c_r.symbol] = local_shares.get(c_r.symbol, 0) + c_r.shares

                broker_positions_ok = not (corrupt_bots_rec or corrupt_manual_rec or corrupt_etfs_rec)
                broker_exact_shares: dict[str, Decimal] = {}
                for bp in broker_positions:
                    sym = bp.symbol.upper()
                    exact_q = Decimal(int(bp.quantity)) + Decimal(str(bp.fractional_quantity or 0.0))
                    broker_exact_shares[sym] = broker_exact_shares.get(sym, Decimal("0")) + exact_q

                all_syms = sorted(set(local_shares.keys()) | set(broker_exact_shares.keys()))
                pos_checked_count = len(all_syms)
                for sym in all_syms:
                    loc_q = local_shares.get(sym, 0)
                    brk_exact = broker_exact_shares.get(sym, Decimal("0"))
                    diff_exact = brk_exact - Decimal(loc_q)
                    if abs(diff_exact) > Decimal("1e-6"):
                        frac_rem = brk_exact - Decimal(int(brk_exact))
                        has_frac = abs(frac_rem) > Decimal("1e-6")
                        item: dict[str, Any] = {
                            "symbol": sym,
                            "local_shares": loc_q,
                            "broker_shares": round(float(brk_exact), 6) if has_frac else int(brk_exact),
                            "diff_shares": round(float(diff_exact), 6) if has_frac else int(diff_exact),
                        }
                        if has_frac:
                            item["fractional_remainder"] = round(float(frac_rem), 6)
                        mismatches.append(item)

            # 2) Account USD Cash / Funds reconciliation (P1-7 / P0-2 / P2-6: factor settlements & confirmed reservations!)
            reserved_usd, unconf_reserved_usd, _ = self._get_buy_reservations(read_only=True)
            confirmed_reserved_usd = round(max(reserved_usd - unconf_reserved_usd, 0.0), 2)
            local_skimmed = round(pools.skimmed_cash_pool_usd, 2)
            tol = max(float(settings.cash_reconcile_tolerance_usd), 0.01)
            needs_review = self.db.list_needs_review_orders()
            cash_mismatch = False
            auto_synced = False

            if broker_balance is not None:
                broker_avail = round(float(broker_balance.available_cash_usd), 2)
                settlement_verified = bool(broker_balance.settlement_verified)
                # P2-6: When total_cash_usd is None, add back ONLY confirmed broker reservations (NEVER queued comps!)
                broker_total = round(
                    float(broker_balance.total_cash_usd)
                    if broker_balance.total_cash_usd is not None
                    else (broker_avail + confirmed_reserved_usd),
                    2,
                )
                local_expected_total = round(pools.broker_cash_usd + local_skimmed, 2)
                if not settlement_verified:
                    # R3 P2-4 / R4 P2-1: Do NOT report a false cash_mismatch when `settlements()` timed out!
                    # Engage the 10s negative failure cache AND retain the confirmed USD balance in
                    # `_live_balance_unverified_cache` (for non-strict mode safety), reporting `unverified`.
                    with self._bal_cache_lock:
                        self._live_balance_cache = None
                        self._live_balance_unverified_cache = broker_balance
                        self._live_balance_fail_until_mono = (
                            time.monotonic() + self._live_balance_fail_ttl_sec
                        )
                    cash_mismatch = False
                    auto_synced = False
                    cash_report = {
                        "supported": True,
                        "status": "unverified",
                        "currency": self.currency,
                        "local_broker_cash_usd": round(pools.broker_cash_usd, 2),
                        "local_skimmed_pool_usd": local_skimmed,
                        "local_expected_broker_usd": local_expected_total,
                        "local_reserved_buy_usd": reserved_usd,
                        "broker_available_cash_usd": broker_avail,
                        "broker_total_cash_usd": broker_total,
                        "effective_broker_cash_usd": None,
                        "pending_settlement_usd": 0.0,
                        "pending_payable_usd": 0.0,
                        "pending_receivable_usd": 0.0,
                        "diff_usd": 0.0,
                        "adjusted_diff_usd": 0.0,
                        "tolerance_usd": tol,
                        "auto_synced": False,
                        "message": f"券商 {'T+2' if self.market == 'TW' else 'T+1'} 未交割款明細暫無法確認（settlements 查詢異常），暫停資金差額判定與自動對齊，待恢復後自動重對帳",
                    }
                else:
                    self._seed_live_balance_cache(broker_balance)
                    pending_settle = round(float(broker_balance.pending_settlement_usd or 0.0), 2)
                    pending_payable = round(
                        max(
                            float(broker_balance.pending_payable_usd or 0.0),
                            max(-pending_settle, 0.0),
                        ),
                        2,
                    )
                    pending_receivable = round(
                        max(
                            float(broker_balance.pending_receivable_usd or 0.0),
                            max(pending_settle, 0.0),
                        ),
                        2,
                    )
                    # Account for unsettled T+1 trade cash when comparing against T+0 local ledger
                    effective_broker_total = round(broker_total + pending_settle, 2)
                    diff_usd = round(effective_broker_total - local_expected_total, 2)
                    adjusted_diff_usd = diff_usd

                    # R2 P0-A / R3 P1-1 / P2-1 / P2-2 / R4 P2-2 / P3-2:
                    # 1) Gate window (exact US bank/DTCC settlement calendar) computes `adjusted_diff_usd` via
                    #    shared `_compute_live_balance_bounds()` so unposted same-day SELLs/BUYs do NOT trigger
                    #    false deficit/surplus alerts or forced-refresh loops!
                    # 2) Sync guard adds +1 US settlement day + 10 calendar days margin (covers US bank holidays
                    #    AND week-long Taiwan Lunar New Year bank closures!) before allowing upward auto-sync!
                    fills_check_failed = False
                    upward_sync_blocked_by_unposted_buy = False
                    gate_r_buy = 0.0
                    gate_r_sell = 0.0
                    tw_payable = None
                    tw_now = self._now_utc() if self.market == "TW" else None
                    try:
                        if tw_now is not None:
                            tw_payable = tw_settlement.combined_payable(self.db, broker_balance, tw_now)
                        gate_r_buy, gate_r_sell = self._get_recent_unsettled_fill_cashflows_usd(
                            now_utc=tw_now,
                            buy_extra_business_days=0,
                            buy_extra_calendar_days=0,
                        )
                        local_free_rec = round(max(pools.broker_cash_usd - reserved_usd, 0.0), 2)
                        _, _, _, _, adjusted_diff_usd, _, _ = self._compute_live_balance_bounds(
                            broker_balance,
                            local_free=local_free_rec,
                            local_expected_total=local_expected_total,
                            skimmed_cash=local_skimmed,
                            all_res=reserved_usd,
                            unconf_res=unconf_reserved_usd,
                            recent_buy_fills=gate_r_buy,
                            recent_sell_fills=gate_r_sell,
                            tw_payable=tw_payable,
                        )
                        if self.market == "TW" and not self._uses_simulated_cash():
                            diff_usd = adjusted_diff_usd
                            effective_broker_total = cents(local_expected_total, adjusted_diff_usd)
                        sync_r_buy, sync_r_sell = self._get_recent_unsettled_fill_cashflows_usd(
                            now_utc=tw_now,
                            buy_extra_business_days=1,
                            buy_extra_calendar_days=10,
                        )
                        unposted_sell_credit = max(sync_r_sell - pending_receivable, 0.0)
                        unposted_buy_payable = round(
                            min(
                                max(sync_r_buy - pending_payable, 0.0),
                                max((effective_broker_total + unposted_sell_credit) - local_expected_total, 0.0),
                            ),
                            2,
                        )
                        upward_sync_blocked_by_unposted_buy = bool(diff_usd > 0 and unposted_buy_payable > 0.01)
                    except Exception:
                        logger.exception("Failed reading recent order_fills during cash reconciliation; refusing auto-sync")
                        fills_check_failed = True
                        upward_sync_blocked_by_unposted_buy = True
                        adjusted_diff_usd = diff_usd

                    cash_mismatch = abs(adjusted_diff_usd) > tol

                    # Phase 12 (P3-10): Auto-initialize brand-new EMPTY unconfirmed live accounts using safe list helpers
                    # (treating ANY corrupt row as NOT empty so corrupt rows never crash reconciliation or trigger auto-init!).
                    # NEVER touches legacy `balance_confirmed is None` accounts with pre-existing `$23,127` balances!
                    is_brand_new_empty_live = False
                    if (
                        self.db.active_mode in LIVE_ACCOUNT_IDS
                        and pools.balance_confirmed is False
                        and abs(pools.broker_cash_usd) <= 0.01
                        and abs(pools.emergency_cash_usd) <= 0.01
                        and abs(pools.sgov_parked_usd) <= 0.01
                        and abs(local_skimmed) <= 0.01
                    ):
                        bn_bots, bn_corrupt_bots = self.db.list_bots_safe()
                        bn_manual, bn_corrupt_manual = self.db.list_manual_positions_safe()
                        bn_etfs, bn_corrupt_etfs = self.db.list_custom_etfs_safe()
                        is_brand_new_empty_live = (
                            len(bn_bots) == 0
                            and len(bn_corrupt_bots) == 0
                            and len(bn_manual) == 0
                            and len(bn_corrupt_manual) == 0
                            and len(bn_etfs) == 0
                            and len(bn_corrupt_etfs) == 0
                            and len(self.db.list_orders(limit=1)) == 0
                        )

                    # A resting limit order reserves funds separately from settled bank cash.
                    fee_rebate_adjusted = False
                    if (
                        (settings.auto_sync_broker_cash or is_brand_new_empty_live)
                        and cash_mismatch
                        and abs(diff_usd) > tol
                        and len(needs_review) == 0
                        and settlement_verified
                        and not (tw_payable and tw_payable.t0_unconfirmed)
                        and abs(pending_settle) <= 0.01
                        and pending_payable <= 0.01
                        and pending_receivable <= 0.01
                        and not fills_check_failed
                        and gate_r_buy <= 0.01
                        and abs(gate_r_sell) <= 0.01
                        and not upward_sync_blocked_by_unposted_buy
                        and broker_total > 0
                        and broker_balance.currency.upper() == self.currency
                        and (not open_orders or (broker_positions_ok and not mismatches))
                        and self._orders_allow_cash_sync(broker_balance, balance_generation)
                    ):
                        prev_cash = pools.broker_cash_usd
                        pools.broker_cash_usd = (cents(effective_broker_total, -local_skimmed) if self.market == "TW"
                                                 else round(max(effective_broker_total - local_skimmed, 0.0), 2))
                        if is_brand_new_empty_live:
                            pools.total_capital_usd = max(
                                round(float(pools.total_capital_usd or 0.0), 2),
                                pools.broker_cash_usd,
                            )
                        self._save_aligned_cash(pools, prev_cash, True if is_brand_new_empty_live else None)
                        self._check_cash_block_recovery_after_pool_change()
                        auto_synced = True
                        local_expected_total = round(pools.broker_cash_usd + local_skimmed, 2)
                        diff_usd = round(effective_broker_total - local_expected_total, 2)
                        adjusted_diff_usd = diff_usd
                        cash_mismatch = abs(adjusted_diff_usd) > tol
                        self._emit(
                            "cash_reconciled",
                            {
                                "previous_broker_cash_usd": prev_cash,
                                "new_broker_cash_usd": pools.broker_cash_usd,
                                "delta_usd": round(pools.broker_cash_usd - prev_cash, 2),
                                "auto_synced": True,
                            },
                        )
                    elif (
                        self.market == "TW"
                        and not sim_cash
                        and not self._is_paper_broker()
                        and not mismatches
                        and not getattr(broker_balance, "settlement_fallback", False)
                        and len(open_orders) == 0
                        and len(needs_review) == 0
                        and settlement_verified
                        and not fills_check_failed
                        and broker_total > 0
                        and broker_balance.currency.upper() == "TWD"
                        and tw_payable is not None and not tw_payable.t0_unconfirmed
                        and allocate(diff_usd) < 0
                        and allocate(adjusted_diff_usd) == allocate(diff_usd)
                        and allocate(effective_broker_total) >= allocate(local_skimmed)
                    ):
                        # Silent conservative downward alignment for Taiwan monthly-rebate T+2 fee gap:
                        # strictly reduces local broker_cash_usd to broker's verified effective balance
                        # inside one atomic transaction (NEVER inflates buying power, NEVER masks external withdrawals).
                        try:
                            # After an outage, missing settlement rows prove no current debit.
                            # Only exact gaps on past dates may then explain a shortfall.
                            posted = (tw_payable.has_reconcile_net if broker_balance.settlement_rows else
                                      pending_payable > 0.01 and gate_r_buy <= pending_payable + 0.01
                                      and gate_r_sell <= pending_receivable + 0.01)
                            shortfall = cents(local_expected_total, -effective_broker_total)
                            prev_cash = pools.broker_cash_usd
                            pools_next = pools.model_copy(deep=True)
                            pools_next.broker_cash_usd = round(max(effective_broker_total - local_skimmed, 0.0), 2)
                            with self.db.atomic():
                                tw_budget, tw_absorbed = self._tw_unsettled_fee_rebate_budget_by_date(
                                    settings, now_utc=tw_now, past_only=not posted or not cash_mismatch,
                                    balance=broker_balance)
                                aligned = (tw_absorbed is not None and self.db.get_pools() == pools
                                           and self._consume_tw_fee_rebate_budget(shortfall, tw_budget, tw_absorbed))
                                if aligned:
                                    self.db.save_pools(pools_next)
                            if aligned:
                                pools = pools_next
                                self._check_cash_block_recovery_after_pool_change()
                                auto_synced = True
                                fee_rebate_adjusted = True
                                local_expected_total = round(pools.broker_cash_usd + local_skimmed, 2)
                                diff_usd = round(effective_broker_total - local_expected_total, 2)
                                adjusted_diff_usd = diff_usd
                                cash_mismatch = abs(adjusted_diff_usd) > tol
                                logger.info(
                                    "Silently aligned TW monthly-rebate T+2 fee settlement delta: %.2f -> %.2f (delta=%.2f TWD)",
                                    prev_cash,
                                    pools.broker_cash_usd,
                                    round(pools.broker_cash_usd - prev_cash, 2),
                                )
                                self._emit(
                                    "cash_reconciled",
                                    {
                                        "previous_broker_cash_usd": prev_cash,
                                        "new_broker_cash_usd": pools.broker_cash_usd,
                                        "delta_usd": round(pools.broker_cash_usd - prev_cash, 2),
                                        "auto_synced": True,
                                        "fee_rebate_adjusted": True,
                                    },
                                )
                        except Exception:
                            logger.exception("Failed silent TW monthly-rebate fee alignment; keeping conservative mismatch")

                    if (tw_payable is not None and not tw_payable.t0_unconfirmed and settlement_verified
                            and not fills_check_failed and allocate(adjusted_diff_usd) == 0 and allocate(diff_usd) == 0
                            and not fee_rebate_adjusted and not open_orders and not mismatches and not needs_review
                            and not getattr(broker_balance, "settlement_fallback", False)):
                        self._mark_past_tw_fee_rebates_absorbed(settings, tw_now)

                    rec_ccy_sym = "NT$" if self.currency == "TWD" else "$"
                    rec_ccy_zh = "台幣" if self.currency == "TWD" else "美元"
                    rec_settle = "T+2" if self.market == "TW" else "T+1"
                    settle_note = f"（含未交割款 {pending_settle:+,.2f}）" if abs(pending_settle) > 0.01 else ""
                    unposted_note = (
                        f"含本機未過帳 {rec_settle} 成交調整；"
                        if (not cash_mismatch and not auto_synced and abs(diff_usd) > tol)
                        else ""
                    )
                    cash_msg = (
                        f"已自動對齊券商{rec_ccy_zh}餘額 {rec_ccy_sym}{effective_broker_total:,.2f}"
                        if auto_synced
                        else (
                            f"交割戶{rec_ccy_zh}資金不符：券商 {rec_ccy_sym}{effective_broker_total:,.2f}{settle_note} vs 本機預期 {rec_ccy_sym}{local_expected_total:,.2f}（差額 {adjusted_diff_usd:+,.2f}）"
                            if cash_mismatch
                            else f"交割戶{rec_ccy_zh}資金一致（{unposted_note}券商 {rec_ccy_sym}{effective_broker_total:,.2f}{settle_note}，可用 {rec_ccy_sym}{broker_avail:,.2f}）"
                        )
                    )
                    cash_report = {
                        "supported": True,
                        "status": "synced" if auto_synced else ("mismatch" if cash_mismatch else "matched"),
                        "currency": self.currency,
                        "local_broker_cash_usd": round(pools.broker_cash_usd, 2),
                        "local_skimmed_pool_usd": local_skimmed,
                        "local_expected_broker_usd": local_expected_total,
                        "local_reserved_buy_usd": reserved_usd,
                        "broker_available_cash_usd": broker_avail,
                        "broker_total_cash_usd": broker_total,
                        "effective_broker_cash_usd": effective_broker_total,
                        "pending_settlement_usd": pending_settle,
                        "pending_payable_usd": pending_payable,
                        "pending_receivable_usd": pending_receivable,
                        "diff_usd": diff_usd,
                        "adjusted_diff_usd": adjusted_diff_usd,
                        "tolerance_usd": tol,
                        "auto_synced": auto_synced,
                        "message": cash_msg,
                    }
                    if fee_rebate_adjusted:
                        cash_report["fee_rebate_adjusted"] = True
            else:
                cash_report = {
                    "supported": False,
                    "status": "unsupported",
                    "currency": self.currency,
                    "local_broker_cash_usd": round(pools.broker_cash_usd, 2),
                    "local_skimmed_pool_usd": local_skimmed,
                    "local_expected_broker_usd": round(pools.broker_cash_usd + local_skimmed, 2),
                    "local_reserved_buy_usd": reserved_usd,
                    "broker_available_cash_usd": None,
                    "broker_total_cash_usd": None,
                    "effective_broker_cash_usd": None,
                    "pending_settlement_usd": 0.0,
                    "diff_usd": 0.0,
                    "tolerance_usd": tol,
                    "auto_synced": False,
                    "message": (
                        "模擬帳號以本機模擬資金池為準，不與券商餘額對帳"
                        if sim_cash
                        else f"券商目前未回傳明確 {self.currency} 交割戶餘額（已安全停用自動對帳以防幣別誤讀）"
                    ),
                }

            overall_mismatch = bool(mismatches) or cash_mismatch or bool(needs_review)
            summary_parts: list[str] = []
            if needs_review:
                summary_parts.append(f"待人工核對跨日委託 {len(needs_review)} 筆")
            if mismatches:
                summary_parts.append(f"庫存不符 {len(mismatches)} 檔")
            elif broker_positions_ok:
                summary_parts.append(f"庫存一致（{pos_checked_count} 檔）")
            if cash_mismatch:
                shown_diff = (
                    cash_report["adjusted_diff_usd"]
                    if cash_report.get("adjusted_diff_usd") is not None
                    else cash_report["diff_usd"]
                )
                summary_parts.append(f"交割戶資金差額 {float(shown_diff):+,.2f} {self.currency}")
            elif cash_report.get("status") == "unverified":
                rec_settle_s = "T+2" if self.market == "TW" else "T+1"
                summary_parts.append(f"{rec_settle_s} 未交割明細暫無法確認（待恢復後重對帳）")
            elif cash_report["supported"]:
                rec_sym_s = "NT$" if self.currency == "TWD" else "$"
                summary_parts.append(
                    f"資金{'已自動對齊' if auto_synced else '一致'}（{rec_sym_s}{cash_report['effective_broker_cash_usd']:,.2f}）"
                )

            verified = broker_positions_ok and (sim_cash or cash_report.get("status") in ("matched", "synced"))
            self._last_reconciliation = {
                "positions_verified": broker_positions_ok,
                "status": "mismatch" if overall_mismatch else ("matched" if verified else "unverified"),
                "last_sync_at": now,
                "open_orders_count": len(open_orders),
                "needs_review_count": len(needs_review),
                "mismatches": mismatches,
                "cash": cash_report,
                "message": (
                    "⚠️ 券商 API 對帳異常："
                    if overall_mismatch
                    else (
                        "券商庫存尚未確認，請重新同步。" if not broker_positions_ok else
                        "券商 API 對帳（未交割明細暫無法確認）："
                        if not verified
                        else "券商 API 對帳一致："
                    )
                )
                + "｜".join(summary_parts),
            }
            if overall_mismatch:
                self._emit("account_mismatch", self._last_reconciliation)
            if (
                self._has_cash_block_state()
                and cash_report.get("supported")
                and cash_report.get("status") != "unverified"
            ):
                # P2-2 / P3-4 / R3 P2-4: Only clear block banner when settlements are verified & requirements covered!
                self._check_cash_block_recovery_after_pool_change()
            return self._last_reconciliation

    def _orders_allow_cash_sync(self, bal, generation):
        """Recheck the orders *after* fetching the bank balance, without spending their reserves."""
        if (self.db.list_needs_review_orders() or self.db.list_compensation_orders(status="processing")
                or generation != self._bal_cache_gen):
            return False
        orders = self.db.list_open_orders()
        if not orders:
            return True
        tw = self.market == "TW" and not bal.buy_settlements_prefunded
        if (self._uses_simulated_cash() or self._is_paper_broker() or bal.total_cash_usd is None
                or not (tw or bal.buy_settlements_prefunded) or not bal.settlement_verified):
            return False
        if not tw and any(o.action == "BUY" for o in orders):
            since = (self._now_utc() - timedelta(seconds=90)).isoformat()
            if any(f["action"] == "BUY" for f in self.db.list_recent_order_fills(since)):
                return False
        ids = [o.broker_order_id for o in orders]
        if len(set(ids)) != len(ids) or not all(ids):
            return False
        for o in orders:
            if (o.status != "submitted" and not (tw and o.status == "partially_filled")
                    or (o.filled_quantity and o.status == "submitted")
                    or evidence.cancelling(o) or o.tentative_fill_price or o.pricing_requires_deals
                    or o.last_fractional_qty or o.manual_fill_reversed or not self.db.booked_fills_match(o)
                    or any(self.db.get_kv(k + o.id) for k in (
                        "identity_conflict:", "price_conflict:", "unverified_cancel:", "evidence_pending:"))):
                return False
        try:
            self._assert_broker_ledger_match()
            if not self.broker.is_healthy():
                return False
            updates = self.broker.sync_open_orders(ids)
            for o in orders:
                update = updates.get(o.broker_order_id)
                if (not self._cancel_owned(o, update) or not update.trade_date_ymd
                        or evidence.incomplete_deals(update)):
                    return False
            return (self.broker.is_healthy() and generation == self._bal_cache_gen
                    and orders == self.db.list_open_orders() and not self.db.list_needs_review_orders()
                    and not self.db.list_compensation_orders(status="processing"))
        except Exception:
            logger.warning("Could not recheck resting orders after balance fetch", exc_info=True)
            return False

    def _apply_verified_broker_balance_sync_locked(
        self,
        bal: BrokerAccountBalance,
        *,
        expected_bal_cache_gen: Optional[int] = None,
        allow_confirm_if_other_pools_zero: bool = False,
        manual_bank_sync: bool = False,
    ) -> dict[str, Any]:
        """Shared strict financial-safety core for BOTH `apply_broker_cash_sync` and `sync_broker_balance_to_pools`.
        Caller MUST hold `self._mutation_lock(...)`.
        - Only verified resting orders can coexist with a balance write.
        - Refuses on currency mismatch, non-finite/negative values, or `settlement_verified=False`.
        - Reconciles dated TW settlements. Retains the US unsettled cash guard.
        - Refuses ANY upward sync while recent local BUY fills remain within the +1 business day / +10 calendar days
          holiday-safe bank posting margin (downward syncs remain allowed).
        - Confirms `balance_confirmed=True` ONLY when `allow_confirm_if_other_pools_zero=True` AND emergency/SGOV
          pools are already zero or already confirmed (NEVER silently confirms legacy `$23,127` placeholders!).
        - Seeds balance cache ONLY AFTER all guards pass, using `expected_bal_cache_gen` so stale pre-lock reads
          cannot overwrite newer cache entries.
        """
        ccy_sym = "NT$" if self.currency == "TWD" else "$"
        settle_lbl = "T+2" if self.market == "TW" else "T+1"

        # Phase 12 R2 P1-1: Refuse writing pools if balance cache generation moved between fetch & lock!
        if expected_bal_cache_gen is not None:
            with self._bal_cache_lock:
                if self._bal_cache_gen != expected_bal_cache_gen:
                    raise ValueError(
                        "同步期間帳戶資金或委託狀態已變動，請重新點擊「同步永豐銀行」以取得最新餘額"
                    )

        if (bal.currency or "").upper() != self.currency:
            raise ValueError(
                f"券商回傳幣別為 {bal.currency!r}（非 {self.currency}），已阻斷套用以防幣別錯置"
            )
        if not math.isfinite(bal.available_cash_usd) or bal.available_cash_usd < 0:
            raise ValueError("券商回傳之交割戶可用餘額數值無效，已拒絕同步")
        if bal.total_cash_usd is not None and (
            not math.isfinite(bal.total_cash_usd) or bal.total_cash_usd < 0
        ):
            raise ValueError("券商回傳之交割戶總餘額數值無效，已拒絕同步")
        if not bal.settlement_verified:
            raise ValueError(
                f"券商 {settle_lbl} 未交割款明細暫無法確認，系統會繼續核對。請稍後再同步交割戶餘額。"
            )
        generation = self._bal_cache_gen if expected_bal_cache_gen is None else expected_bal_cache_gen
        if not self._orders_allow_cash_sync(bal, generation):
            raise ValueError("在途掛單或成交回報尚待核對，未變更交割戶餘額。系統會繼續對帳，請稍後再同步。")

        pending_settle = round(float(bal.pending_settlement_usd or 0.0), 2)
        pending_payable = round(
            max(float(bal.pending_payable_usd or 0.0), max(-pending_settle, 0.0)), 2
        )
        pending_receivable = round(
            max(float(bal.pending_receivable_usd or 0.0), max(pending_settle, 0.0)), 2
        )
        tw = None
        if self.market == "TW" and not self._uses_simulated_cash():
            tw = tw_settlement.combined_payable(self.db, bal, self._now_utc())
            if tw.t0_unconfirmed:
                if self._now_utc().astimezone(TW_TZ).hour < 10:
                    raise ValueError("今日台股 T+2 到期交割款尚待確認銀行是否已扣款／入帳（通常於上午 10:00 前自動確認；若您已核對永豐網銀確認已完成交割，可點選「確認今日交割已完成並同步」立即解除）後再同步交割戶餘額")
                raise ValueError("今日台股 T+2 交割款因同時有其他出入金或缺少扣款前基準，系統無法自動判斷銀行是否已交割；請核對永豐網銀確認今日交割已完成後，點選「確認今日交割已完成並同步」即可立即解除並同步交割戶餘額")
        elif abs(pending_settle) > 0.01 or pending_payable > 0.01 or pending_receivable > 0.01:
            raise ValueError(
                f"帳戶尚有未交割款（應付 -{ccy_sym}{pending_payable:,.2f}／應收 +{ccy_sym}{pending_receivable:,.2f} {self.currency}，{settle_lbl} 交割中），"
                "禁止覆寫本機交割戶餘額以免重複計算購買力或抹除未入帳賣出款"
            )
        if tw is None:
            try:
                nominal_buy_fills, nominal_sell_fills = self._get_recent_unsettled_fill_cashflows_usd(
                    buy_extra_business_days=0,
                    buy_extra_calendar_days=0,
                )
            except Exception as exc:
                logger.exception("Failed reading nominal unsettled order_fills during broker cash sync")
                raise ValueError(
                    f"無法讀取近期成交明細以驗證 {settle_lbl} 未交割部位（{exc}），已阻斷同步交割戶餘額"
                ) from exc
            if nominal_buy_fills > 0.01 or nominal_sell_fills > 0.01:
                if nominal_buy_fills > 0.01:
                    raise ValueError(
                        f"尚有未完成 {settle_lbl} 交割之約 {ccy_sym}{nominal_buy_fills:,.2f} {self.currency} 本機買進成交尚未反映於券商交割餘額（賣出應收 {ccy_sym}{nominal_sell_fills:,.2f}），"
                        "禁止此時雙向覆寫交割戶餘額以免解除防違約保護或重複計算購買力"
                    )
                raise ValueError(
                    f"尚有未完成 {settle_lbl} 交割之約 {ccy_sym}{nominal_sell_fills:,.2f} {self.currency} 本機賣出成交尚未反映於券商交割餘額，"
                    "禁止此時覆寫交割戶餘額以免抹除未入帳賣出款"
                )

        all_res, unconf_res, _ = self._get_buy_reservations(read_only=True)
        confirmed_res = round(max(all_res - unconf_res, 0.0), 2)
        broker_total = round(
            float(bal.total_cash_usd)
            if bal.total_cash_usd is not None
            else (float(bal.available_cash_usd) + confirmed_res),
            2,
        )
        pools = self.db.get_pools()
        prev_cash = round(pools.broker_cash_usd, 2)
        settled_total = broker_total
        if tw is not None:
            settled_total = cents(broker_total, tw.net_for_reconcile if tw.has_reconcile_net
                                  else cents(pending_receivable, -tw.recorded))
            new_cash = cents(settled_total, -max(pools.skimmed_cash_pool_usd, 0))
        else:
            new_cash = round(max(broker_total - pools.skimmed_cash_pool_usd, 0.0), 2)
        # R2 P0-A / R3 P1-1 / P2-1 / P2-2 / Phase 12 P1-1: Refuse UPWARD sync while recent local BUY fills
        # remain within +1 business day + 10 calendar days holiday-safe bank posting margin!
        if tw is None and new_cash > prev_cash + 0.01:
            try:
                recent_buy_fills, recent_sell_fills = self._get_recent_unsettled_fill_cashflows_usd(
                    buy_extra_business_days=1,
                    buy_extra_calendar_days=10,
                )
            except Exception as exc:
                logger.exception("Failed reading recent order_fills during broker cash sync")
                raise ValueError(
                    f"無法讀取近期成交明細以驗證 {settle_lbl} 應付款（{exc}），已阻斷調高交割戶餘額"
                ) from exc
            local_exp_sync = round(pools.broker_cash_usd + pools.skimmed_cash_pool_usd, 2)
            unposted_buy_sync = round(
                min(
                    recent_buy_fills,
                    max((broker_total + recent_sell_fills) - local_exp_sync, 0.0),
                ),
                2,
            )
            if unposted_buy_sync > 0.01:
                raise ValueError(
                    f"尚有未滿 {settle_lbl} 交割寬限期之約 {ccy_sym}{unposted_buy_sync:,.2f} {self.currency} 本機買進成交尚未反映於券商交割餘額或 {settle_lbl} 應付款明細，"
                    "已阻斷調高交割戶餘額以防重複購買力（向下調低餘額不受限制；若您剛新入金需立即使用，可於資金池面板手動調整交割戶餘額）"
                )

        # Phase 12 P2-3: Only auto-confirm pools when other reserve pools (emergency/SGOV/skimmed) are zero or already confirmed!
        # NEVER silently confirm a legacy `$23,127` unconfirmed emergency cash placeholder!
        other_pools_unconfirmed = (pools.balance_confirmed is not True) and (
            abs(float(pools.emergency_cash_usd or 0.0)) > 0.01
            or abs(float(pools.sgov_parked_usd or 0.0)) > 0.01
            or abs(float(pools.skimmed_cash_pool_usd or 0.0)) > 0.01
        )
        confirm_arg: Optional[bool] = (
            True if (allow_confirm_if_other_pools_zero and not other_pools_unconfirmed) else None
        )

        pools.broker_cash_usd = new_cash
        if manual_bank_sync:
            pools.total_capital_usd = max(
                round(float(pools.total_capital_usd or 0.0), 2),
                round(new_cash + pools.emergency_cash_usd + pools.sgov_parked_usd, 2),
            )
        saved = self._save_aligned_cash(pools, prev_cash, confirm_arg)
        if expected_bal_cache_gen is not None:
            self._seed_live_balance_cache(bal, expected_gen=expected_bal_cache_gen)
        else:
            self._invalidate_live_balance_cache()

        recon = self.reconcile_positions()
        self._check_cash_block_recovery_after_pool_change()
        other_note = (
            "（其餘預備金欄位尚待您於錢包確認或調整）" if other_pools_unconfirmed else ""
        )
        payload = {
            "ok": True,
            "currency": self.currency,
            "previous_broker_cash_usd": prev_cash,
            "new_broker_cash_usd": new_cash,
            "delta_usd": round(new_cash - prev_cash, 2),
            "broker_total_cash_usd": broker_total,
            "broker_available_cash_usd": round(float(bal.available_cash_usd), 2),
            "effective_broker_cash_usd": settled_total,
            "pools": saved.model_dump(),
            "reconciliation": recon,
            "manual_bank_sync": manual_bank_sync,
            "message": f"已同步永豐帳戶資金餘額：{ccy_sym}{new_cash:,.2f}{other_note}",
        }
        self._emit("cash_reconciled", payload)
        return payload

    def apply_broker_cash_sync(self) -> dict[str, Any]:
        """Align local cash with the verified bank balance and pending settlements."""
        with self._mutation_lock("apply_broker_cash_sync"):
            if self._uses_simulated_cash():
                raise ValueError("模擬帳號沒有真實銀行餘額，請直接在錢包手動調整模擬資金")
            generation = self._bal_cache_gen
            bal = self.broker.get_account_balance()
            if bal is None:
                raise ValueError(f"目前券商模式未回傳實盤 {self.currency} 餘額，無法自動套用")
            return self._apply_verified_broker_balance_sync_locked(
                bal,
                expected_bal_cache_gen=generation,
                allow_confirm_if_other_pools_zero=False,
                manual_bank_sync=False,
            )

    def patch_pools(self, req: PoolPatchRequest) -> dict[str, Any]:
        """P1-13 / R2 P3-5: Single-field PATCH with optimistic version locking.
        Only confirms `balance_confirmed=True` when `confirm_balance=True` or a cash-balance field
        is explicitly edited (`broker_cash_usd`, `emergency_cash_usd`, `skimmed_cash_pool_usd`,
        `sgov_parked_usd`). Empty patches, `confirm_balance=False`, and target-ratio edits NEVER
        silently confirm unverified cash reserves!
        """
        cash_fields = {
            "broker_cash_usd",
            "emergency_cash_usd",
            "skimmed_cash_pool_usd",
            "sgov_parked_usd",
        }
        with self._mutation_lock("patch_pools"):
            cur = self.db.get_pools()
            patch = req.model_dump(exclude_none=True, exclude={"expected_version", "confirm_balance"})
            data = cur.model_dump()
            data.update(patch)
            cash_edited = any(k in patch for k in cash_fields)
            confirm_arg: Optional[bool]
            if req.confirm_balance is True:
                confirm_arg = True
            elif req.confirm_balance is False:
                confirm_arg = False
            elif cash_edited:
                confirm_arg = True
            else:
                confirm_arg = None
            updated = PoolAllocation.model_validate(data)
            saved = self.db.save_pools(
                updated,
                expected_version=req.expected_version,
                confirm_balance=confirm_arg,
            )
            self._invalidate_live_balance_cache()
            self._check_cash_block_recovery_after_pool_change()
            self._emit("pools_updated", saved.model_dump())
            return saved.model_dump()

    def sync_broker_balance_to_pools(self) -> dict[str, Any]:
        """Phase 12 (P1-1 / P2-3 / P2-4 / P3-8): Explicit user-triggered 1-click sync of live SinoPac bank
        cash into local pools, delegating ALL settlement, holiday-margin unposted-buy, open-order,
        and legacy-placeholder guards to `_apply_verified_broker_balance_sync_locked()`.
        """
        if self._is_paper_broker():
            raise ValueError("紙上模擬帳號沒有外部券商銀行餘額，請直接手動調整資金池")
        if self.db.active_mode in SIMULATION_ACCOUNT_IDS:
            live_label = "永豐台股實盤" if self.market == "TW" else "永豐美股實盤"
            raise ValueError(
                "永豐模擬環境不提供真實銀行交割戶餘額，請直接在錢包手動調整模擬資金；"
                f"真實銀行現金請切換至「{live_label}」讀取"
            )

        if not self.broker.is_healthy():
            self.ensure_broker_connected_safe()
        with self._engine_lock:
            broker_ref = self.broker
            broker_gen = self._broker_generation
        with self._bal_cache_lock:
            bal_cache_gen = self._bal_cache_gen
        if not broker_ref.is_healthy():
            st = broker_ref.get_status()
            raise ValueError(
                f"券商尚未連線（{st.message or '請先檢查 API Key 與 CA 憑證設定'}），無法讀取銀行交割戶餘額"
            )

        bal = broker_ref.get_account_balance()
        if bal is None:
            raise ValueError(
                f"永豐 API 目前未回傳 {self.currency} 銀行交割戶餘額，請確認帳戶權限或稍後重試"
            )

        with self._mutation_lock("sync_broker_balance_to_pools"):
            if self._broker_generation != broker_gen:
                raise ValueError("同步期間券商連線已重新載入，請再試一次")
            return self._apply_verified_broker_balance_sync_locked(
                bal,
                expected_bal_cache_gen=bal_cache_gen,
                allow_confirm_if_other_pools_zero=True,
                manual_bank_sync=True,
            )

    def withdraw_skimmed_cash(
        self,
        amount_usd: float,
        destination: str = "external",
        idempotency_key: Optional[str] = None,
    ) -> dict[str, Any]:
        """P1-13 / P1-2 (Round 5): Record withdrawal of skimmed profit atomically WITH audit ledger entry & idempotency dedup."""
        eff_idem = (idempotency_key or "").strip() or None
        with self._mutation_lock("withdraw_skimmed_cash"):
            if eff_idem:
                cached = self.db.get_idempotency_result(eff_idem)
                if cached and cached.get("kind") == "withdraw_skimmed" and isinstance(cached.get("result"), dict):
                    return cached["result"]
            amt = round(float(amount_usd), 2)
            if amt <= 0:
                raise ValueError("提領金額必須大於 0")
            with self.db.atomic():
                pools = self.db.get_pools()
                if amt > pools.skimmed_cash_pool_usd + 0.01:
                    raise ValueError(
                        f"欲提領 {self._cur()}{amt:,.2f} 超過目前抽水現金池餘額 {self._cur()}{pools.skimmed_cash_pool_usd:,.2f}"
                    )
                pools.skimmed_cash_pool_usd = round(max(pools.skimmed_cash_pool_usd - amt, 0.0), 2)
                if destination == "emergency":
                    pools.emergency_cash_usd = round(pools.emergency_cash_usd + amt, 2)
                self.db.save_pools(pools)
                self.db.save_ledger_entry(
                    CashflowEntry(
                        id=f"wd-{uuid.uuid4().hex[:8]}",
                        bot_id="system",
                        bot_name="抽水資金提領稽核",
                        symbol=self.currency,
                        cycle_count=0,
                        tier_label=(
                            "抽水轉入玉山應急預備金"
                            if destination == "emergency"
                            else "抽水現金提領匯出"
                        ),
                        shares_sold=0,
                        avg_cost=0.0,
                        sell_price=0.0,
                        gross_proceeds_usd=amt,
                        fee_usd=0.0,
                        realized_profit_usd=0.0,
                        principal_returned_usd=0.0,
                        profit_skimmed_usd=-amt,
                        profit_compounded_usd=0.0,
                        created_at=utc_now_iso(),
                    )
                )
                res_payload = pools.model_dump()
                if eff_idem:
                    self.db.save_idempotency_result(
                        eff_idem, {"kind": "withdraw_skimmed", "result": res_payload}
                    )
            self._invalidate_live_balance_cache()
            self._check_cash_block_recovery_after_pool_change()
            self._emit("pools_updated", res_payload)
            return res_payload

    def get_last_eval_stage_errors(self) -> list[str]:
        """R1-P2-2: Return isolated stage/bot errors from the most recent `evaluate_all_bots()` call
        so monitor health & Telegram alerts NEVER stay silently green when `sync_broker_orders` fails!
        """
        return list(self._last_eval_stage_errors)

    def evaluate_all_bots(self) -> list[dict[str, Any]]:
        with self._engine_lock:
            self._last_eval_stage_errors = []
            self._flush_unsent_rollbacks()
            self._prune_expired_blocked_requirements()
            self._flush_pending_cash_recovery()
            all_events: list[dict[str, Any]] = []
            # 0a) Proactive session liveness probe for idle non-paper brokers (detects silent overnight drops!)
            if not self._is_paper_broker() and self.broker.is_healthy():
                try:
                    self.broker.check_session_health()
                except Exception as exc:
                    logger.exception("Broker session health probe failed")
                    self._last_eval_stage_errors.append(f"session_health: {exc}")
            # 0b) Wave 1 (6): open facts beat the calendar (typhoon / unscheduled closure) + P0-4 CA expiry warning
            try:
                all_events.extend(self._update_tw_market_open_facts())
                all_events.extend(self._maybe_emit_ca_expiry_warning())
            except MutationCancelledError:
                raise
            except Exception as exc:
                logger.exception("Market open-fact / CA expiry check failed")
                self._last_eval_stage_errors.append(f"market_facts: {exc}")
            # P1-10 / P2-4 / P2-7: Load healthy bots & custom ETFs safely (skip & alert corrupt rows!)
            bots, corrupt_bots = self.db.list_bots_safe()
            all_events.extend(self._report_corrupt_bots(corrupt_bots))
            # 0c) Wave 2 (A4): ex-dividend scaling / ex-right pause BEFORE any 08:30 order is placed; record closes
            try:
                all_events.extend(self._check_tw_corporate_actions(bots))
                self._record_tw_closes(bots, self.get_market_session())
                bots = self.db.list_bots_safe()[0]
            except MutationCancelledError:
                raise
            except Exception as exc:
                logger.exception("TW corporate-action check failed")
                self._last_eval_stage_errors.append(f"corporate_action: {exc}")
            custom_etfs_eval, corrupt_etfs_eval = self.db.list_custom_etfs_safe()
            all_events.extend(self._report_corrupt_custom_etfs(corrupt_etfs_eval))
            manual_eval, corrupt_manual_eval = self.db.list_manual_positions_safe()
            all_events.extend(self._report_corrupt_manual_positions(corrupt_manual_eval))
            resting = (
                self.db.list_compensation_orders(status="resting_limit")
                + self.db.list_compensation_orders(status="queued")
                + self.db.list_compensation_orders(status="processing")
            )
            etfs_by_id_eval = {e.id: e for e in custom_etfs_eval}
            syms = list(
                {
                    s
                    for b in bots
                    if (not b.is_paused and b.status != "paused")
                    or b.pause_reason == "auto_reject_cooldown"
                    for s in self._bot_market_symbols(b, etfs_by_id_eval)
                }
                | {c.symbol for c in resting}
            )
            # Phase 11 P2-3 Case A & R2 P2-A: Auto-seed base_prices for unanchored OR partially-anchored Custom ETFs
            # once all constituent quotes recover (zero extra network calls — reads already-cached/streaming quotes only!).
            unseeded_etfs = [
                e
                for e in custom_etfs_eval
                if any(float(e.base_prices.get(c.symbol) or 0.0) <= 0 for c in e.constituents)
            ]
            for e_un in unseeded_etfs:
                try:
                    q_un: dict[str, Quote] = {}
                    for c_un in e_un.constituents:
                        q_cand = (
                            self.broker.get_cached_quote_with_age(c_un.symbol)[0]
                            if hasattr(self.broker, "get_cached_quote_with_age")
                            else None
                        )
                        if q_cand is None:
                            q_cand = self.market_data.get_cached_or_fallback_quote(c_un.symbol)
                        q_un[c_un.symbol] = q_cand
                    if all(self._is_quote_usable_for_valuation(q_un.get(c_un.symbol)) for c_un in e_un.constituents):
                        if self._rebase_custom_etf_nav(e_un, q_un, require_all_quotes=False):
                            e_un.updated_at = utc_now_iso()
                            self.db.save_custom_etf(e_un)
                except Exception:
                    logger.debug("Deferred auto-seed for unanchored custom ETF %s", e_un.id)
            # P2-2: Shared subscription symbol set across active bots, resting comps, held bots/manual/ETFs
            sub_syms, priority_syms = self._collect_subscription_symbols(
                bots=bots, resting=resting, manual=manual_eval, custom_etfs=custom_etfs_eval
            )
            # Streaming-first: keep all active/held contracts subscribed passively (0 daily quota bytes!)
            if sub_syms and not self._is_paper_broker() and self.broker.is_healthy():
                try:
                    odd_syms = self._odd_lot_subscription_symbols(bots, manual_eval, custom_etfs_eval)
                    if odd_syms:
                        self.broker.sync_subscriptions(
                            sub_syms, priority_symbols=priority_syms, odd_lot_symbols=odd_syms
                        )
                    else:
                        self.broker.sync_subscriptions(sub_syms, priority_symbols=priority_syms)
                except Exception as exc:
                    logger.debug("Broker sync_subscriptions skipped during evaluate_all_bots: %s", exc)
            if syms:
                try:
                    self.broker.prefetch_quotes(syms)
                except MutationCancelledError:
                    raise
                except Exception as exc:
                    logger.exception("Broker prefetch_quotes failed; continuing with per-symbol fallback")
                    self._last_eval_stage_errors.append(f"prefetch_quotes: {exc}")
            # 1) Always sync open live broker orders first so fills/cancels settle before strategy evaluation!
            # Pass periodic=True so Shioaji callback-driven throttling avoids redundant update_status() polling!
            try:
                try:
                    all_events.extend(self.sync_broker_orders(periodic=True))
                except TypeError as te:
                    if "periodic" in str(te):
                        all_events.extend(self.sync_broker_orders())
                    else:
                        raise
            except MutationCancelledError:
                raise
            except Exception as exc:
                logger.exception("sync_broker_orders failed inside evaluate_all_bots; continuing to protect bots")
                self._last_eval_stage_errors.append(f"sync_broker_orders: {exc}")
            # 2) Check resting target-locked limit sell orders & open queued-MKT best-price reprices
            try:
                all_events.extend(self.evaluate_resting_compensation_orders())
            except MutationCancelledError:
                raise
            except Exception as exc:
                logger.exception("evaluate_resting_compensation_orders failed; continuing bot evaluation")
                self._last_eval_stage_errors.append(f"resting_comp: {exc}")
            try:
                all_events.extend(self._drive_open_mkt_reprices())
            except MutationCancelledError:
                raise
            except Exception as exc:
                logger.exception("_drive_open_mkt_reprices failed; continuing bot evaluation")
                self._last_eval_stage_errors.append(f"open_mkt_reprice: {exc}")
            # 3) Safely auto-recover cooldown-paused bots & evaluate ALL healthy bots with per-bot fault isolation!
            settings = self.db.get_settings()
            fresh_bots, fresh_corrupt = self.db.list_bots_safe()
            all_events.extend(self._report_corrupt_bots(fresh_corrupt))
            for bot in fresh_bots:
                if bot.is_paused or bot.status == "paused":
                    self._untradable_rth_since.pop(bot.id, None)
                    if bot.pause_reason == "auto_reject_cooldown":
                        try:
                            rec_ev = self._attempt_safe_bot_auto_recovery(bot, settings)
                            if rec_ev is not None:
                                all_events.append(rec_ev)
                                bot = self.db.get_bot(bot.id) or bot
                        except MutationCancelledError:
                            raise
                        except Exception as exc:
                            logger.exception("Auto-recovery check failed for bot %s (%s)", bot.id, bot.symbol)
                            self._last_eval_stage_errors.append(f"bot_recover({bot.symbol}): {exc}")
                exit_only_eval = (
                    self._is_exit_only_cooldown(bot) and bot.total_shares > 0 and not bot.custom_etf_id
                )
                if (not bot.is_paused and bot.status != "paused") or exit_only_eval:
                    try:
                        bot_evs = self.evaluate_bot(bot)
                        all_events.extend(bot_evs)
                        if self._bot_eval_error_counts.get(bot.id, 0) > 0:
                            self._bot_eval_error_counts[bot.id] = 0
                            if self._bot_eval_alert_active.pop(bot.id, False):
                                ok_ev = {
                                    "event": "bot_eval_recovered",
                                    "bot_id": bot.id,
                                    "bot_name": bot.name,
                                    "symbol": bot.symbol,
                                    "reason": "機器人已恢復正常評估與盯盤保護",
                                }
                                all_events.append(ok_ev)
                                self._emit("bot_eval_recovered", ok_ev)
                    except MutationCancelledError:
                        raise
                    except Exception as exc:
                        err_cnt = self._bot_eval_error_counts.get(bot.id, 0) + 1
                        self._bot_eval_error_counts[bot.id] = err_cnt
                        self._last_eval_stage_errors.append(f"evaluate_bot({bot.symbol}): {exc}")
                        logger.exception(
                            "Isolated evaluate_bot failure #%d for bot %s (%s); continuing remaining bots",
                            err_cnt,
                            bot.id,
                            bot.symbol,
                        )
                        if err_cnt >= 2:
                            now_m = time.monotonic()
                            last_m = self._bot_eval_last_alert_mono.get(bot.id, 0.0)
                            if (not self._bot_eval_alert_active.get(bot.id)) or (now_m - last_m >= 600.0):
                                self._bot_eval_alert_active[bot.id] = True
                                self._bot_eval_last_alert_mono[bot.id] = now_m
                                err_ev = {
                                    "event": "bot_eval_error",
                                    "bot_id": bot.id,
                                    "bot_name": bot.name,
                                    "symbol": bot.symbol,
                                    "reason": f"連續 {err_cnt} 次評估異常（將於下輪自動重試，不影響其餘機器人）：{str(exc)[:180]}",
                                }
                                all_events.append(err_ev)
                                self._emit("bot_eval_error", err_ev)
            return all_events

    # ---------- Manual Quick Order ----------

    def _manual_leg_receipt(self, result):
        """A review or execution may have superseded the original submission event."""
        oid = (result.get("order") or {}).get("id")
        live = self.db.get_order_by_id(oid) if oid else None
        if live:
            result["order"] = live.model_dump()
            if live.status in ("needs_review", "unknown", "pending_submit"):
                result.update(event="order_unknown", unknown=True)
            elif result.get("event") == "order_submitted":
                result["event"] = {"filled": "order_filled", "partially_filled": "order_partial_filled",
                                   "cancelled": "order_cancelled", "rejected": "order_rejected"}.get(
                                       live.status, "order_submitted")
        return result

    def _build_manual_idempotent_replay(self, existing_ord: OrderRecord) -> dict[str, Any]:
        """P1-1 (Round 5): Replay manual bot order strictly by live DB status (NEVER misreport rejected/pending_submit!)."""
        st = existing_ord.status
        if st == "filled":
            ev_name = "order_filled"
            msg = None
        elif st in ("unknown", "pending_submit", "needs_review"):
            ev_name = "order_unknown"
            msg = (
                "委託可能已送至券商，系統正在核對，"
                f"請先檢查{self._broker_check_hint()}，切勿重複送單"
            )
        elif st == "rejected":
            ev_name = "order_rejected"
            msg = existing_ord.note or "先前同識別碼委託已遭券商拒單，請調整後以新單重試"
        elif st == "cancelled":
            ev_name = "order_cancelled"
            msg = existing_ord.note or "先前同識別碼委託已撤銷"
        else:
            ev_name = "order_submitted"
            msg = None
        payload: dict[str, Any] = {
            "event": ev_name,
            "order": existing_ord.model_dump(),
            "idempotent_replay": True,
        }
        if ev_name == "order_unknown":
            payload["unknown"] = True
        if msg:
            payload["message"] = msg
        return payload

    def _manual_split_receipt(self, legs, requested):
        uncertain = next((r for r in legs if spot_receipt.uncertain_leg(r)), None)
        cancelled = next((r for r in legs if r.get("event") == "order_cancelled"), None)
        base = uncertain or cancelled or legs[0]
        sent = spot_receipt.dispatched_total({"split_results": legs})
        pending = sum(spot_receipt.uncertain_quantity(r) for r in legs)
        failed = max(0, requested - sent - pending)
        partial = bool(failed and sent)
        result = dict(base, requested_quantity=requested, sent_quantity=sent, failed_quantity=failed,
                      uncertain_quantity=pending, partial_failure=partial, unknown=bool(uncertain),
                      split_legs_count=len(legs), split_results=legs)
        if uncertain:
            result.update(event="order_unknown", message=(
                f"台股拆單預計 {requested:,} 股，已確認送出 {sent:,} 股，另有 {pending:,} 股待核對。"
                "系統會繼續對帳，請先查看券商委託明細，勿重複送單。"))
        elif partial:
            result["message"] = f"⚠️ 台股拆單部分送出（已送 {sent:,}/{requested:,} 股，尚有 {failed:,} 股未送出）"
        return result

    def _store_deferred_sale(self, bot, draft, plan):
        """Save the two portable receipts with the draft, before the broker can see it."""
        anchor = plan.get("last_accepted_order_id") or draft.id
        previous = plan.get("order_id")
        if previous and previous != anchor:
            self.db.delete_kv("deferred_t1_plan:" + previous)
        plan["order_id"] = anchor
        # The normal submit guard runs after this transaction. Bind the
        # original live draft now so its portable plan survives a restart.
        if (anchor == draft.id and self.db.active_mode in LIVE_ACCOUNT_IDS
                and not evidence.account_matches(self.db, anchor, self._session_order_identity(), bind=True)):
            raise ValueError("無法確認拆單賣出的下單帳戶，已停止送單。")
        plan["account_digest"] = self.db.get_kv("order_acct:" + anchor)
        for today, field in ((True, "today_receipt"), (False, "receipt")):
            qty = plan["today_rem_qty" if today else "t1_rem_qty"]
            if not qty:
                plan[field] = None
                continue
            child = dict(plan)
            if today:
                child.update(target_et_date=draft.effective_et_date or draft.submitted_et_date,
                             reason="手動賣出首筆已確認，續送剩餘零股")
            intent = plan["today_intent_id" if today else "intent_id"]
            _, plan[field] = self._manual_bot_queue_receipt(
                bot, "SELL", qty, intent, t1_locked=not today, deferred_plan=child)
        self.db.set_kv("deferred_t1_plan:" + anchor, json.dumps(plan, ensure_ascii=False))

    def _recover_deferred_sales(self):
        """Also recover committed fills that no longer appear in the broker polling window."""
        if self.market != "TW" or not self.broker.is_healthy():
            return
        with self._engine_lock:
            for oid in self.db.deferred_sale_ids():
                try:
                    order = self.db.get_order_by_id(oid)
                    if order:
                        if (order.status == "expired" or (order.status == "cancelled" and not order.reject_category
                                and not evidence.cancelling(order) and self._order_session_closed(order))):
                            with self.db.atomic():
                                self._settle_session_expiry(order)
                        else:
                            self._resolve_deferred_t1(order)
                except (ValueError, KeyError, TypeError):
                    logger.exception("Invalid deferred sale plan for order %s", oid)

    @staticmethod
    def _deferred_child(plan, order, today):
        receipt = plan.get("today_receipt" if today else "receipt") or {}
        comp = receipt.get("compensation") or {}
        # Native receipts keep scheduling data in compensation. Earlier Python
        # plans only stored tomorrow's date and reason at the top level.
        nested = {**receipt, **comp}
        qty = int(plan.get("today_rem_qty" if today else "t1_rem_qty",
                           nested.get("quantity", 0 if today else plan.get("t1_rem", 0))) or 0)
        if not qty:
            return None
        if qty < 0 or any(nested.get(k, v) != v for k, v in {
            "bot_id": order.bot_id, "symbol": order.symbol, "cycle_count": order.cycle_count,
            "action": "SELL", "source": "bot", "leg_type": "manual_bot", "quantity": qty, "status": "queued",
        }.items()):
            raise ValueError("預約賣出資料與原委託不符")
        target = nested.get("target_et_date") or plan.get("target_et_date")
        if today and not target:
            target = order.effective_et_date or order.submitted_et_date
        reason = nested.get("reason") or plan.get("reason") or (
            "手動賣出首筆已確認，續送剩餘零股" if today else "手動賣出，次一交易日 09:00 自動出場")
        floor = nested.get("min_sell_floor_price")
        return dict(order_id=order.id, comp_id=comp.get("id"), quantity=qty, reason=reason,
                    target_et_date=date.fromisoformat(target).isoformat(),
                    limit_price=nested.get("limit_price") or nested.get("original_trigger_price")
                    or plan.get("limit_price") or order.limit_price,
                    order_type=nested.get("order_type") or plan.get("order_type") or order.order_type,
                    tif=nested.get("tif") or plan.get("tif") or order.tif,
                    min_sell_floor_price=floor if floor is not None else plan.get("min_sell_floor_price"))

    def _settle_session_expiry(self, order):
        """Inside the closing transaction, reserve only the first lot's unfilled
        shares before testing available inventory for the independent lots."""
        roll = self._on_order_session_expired(order)
        self._resolve_deferred_t1(order, session_expired=True)
        return roll

    def _resolve_deferred_t1(self, order, *, session_expired=False):
        """Consume the accepted sale and reserve only missing children, all or none."""
        if order.leg_type != "manual_bot" or order.action != "SELL" or self.market != "TW":
            return None
        marker = "deferred_t1_plan:" + order.id
        with self.db.atomic():
            raw = self.db.get_kv(marker)
            if not raw:
                return None
            order = self.db.get_order_by_id(order.id)
            if (not order or evidence.cancelling(order) or order.status == "rejected" or order.reject_category
                    or (order.status in ("cancelled", "expired") and not session_expired)):
                self.db.delete_kv(marker)
                return None
            if not session_expired and order.status not in ("submitted", "partially_filled", "filled"):
                return None
            plan = json.loads(raw)
            key = plan.get("key") or plan.get("idempotency_key")
            bot = self.db.get_bot_checked(order.bot_id)
            if (not bot or bot.custom_etf_id or not key or bot.id != plan.get("bot_id")
                    or plan.get("order_id", order.id) != order.id or plan.get("symbol", bot.symbol) != bot.symbol
                    or bot.symbol != order.symbol or bot.cycle_count != order.cycle_count
                    or plan.get("cycle_count", bot.cycle_count) != bot.cycle_count
                    or (order.idempotency_key and order.idempotency_key != key
                        and not order.idempotency_key.startswith(key + "|twleg|"))
                    or self.is_kill_switch_active() or self.db.get_kv("comp_rem_cancelled:" + key)):
                self.db.delete_kv(marker)
                return None
            parent = self.db.get_kv("order_acct:" + order.id)
            digest = parent or plan.get("account_digest")
            if (parent and plan.get("account_digest") not in (None, parent)
                    or not digest and self.db.active_mode in LIVE_ACCOUNT_IDS):
                # Keep the plan for reconciliation. A session pin alone cannot prove ownership.
                return None
            pending = []
            for today in (True, False):
                intents = (key + "|today_rem", key + "|today") if today else (key + "|t1",)
                child = self._deferred_child(plan, order, today)
                if not child or any(self.db.get_idempotency_result(i) or self.db.get_kv("comp_rem_cancelled:" + i)
                                    for i in intents):
                    continue
                if self.db.find_compensation_by_intent(*intents):
                    continue
                if child["comp_id"] and (self.db.get_compensation_order(child["comp_id"])
                                         or self.db.get_kv("comp_rem_cancelled:" + child["comp_id"])):
                    continue
                child["account_digest"] = digest
                pending.append((today, intents[0], child))
            if sum(c["quantity"] for _, _, c in pending) > self._get_free_bot_sell_shares(bot, t1=False):
                self.db.delete_kv(marker)
                return None
            result = None
            for today, intent, child in pending:
                result = self._queue_manual_bot_order(
                    bot, "SELL", child["quantity"], intent, t1_locked=not today, deferred_plan=child)
            self.db.delete_kv(marker)
            return result

    def _manual_bot_replay(self, key, quantity):
        """Resolve durable child intents before any cash, session, disposition or T+1 scheduling decision."""
        cached = self.db.get_idempotency_result(key)
        saved = (cached or {}).get("result")
        if cached and (cached.get("kind") != "manual_bot" or not isinstance(saved, dict)):
            raise spot_receipt.OrderConflict("此識別碼已用於其他操作，請核對原委託。")
        if replay := self._replay_etf_trigger(key, saved):
            return replay
        deferred = self.db.get_idempotency_result(key + "|t1")
        same_day = (self.db.get_idempotency_result(key + "|today_rem")
                    or self.db.get_idempotency_result(key + "|today"))
        children = {}
        for name, child in (("t1", deferred), ("today", same_day)):
            data = ((child or {}).get("result") or {}).get("compensation") or (saved or {}).get(name + "_compensation")
            current = self.db.get_compensation_order(data["id"]) if data else None
            if self.market == "TW" and (not current or current.status not in ("queued", "processing", "resting_limit")):
                intents = (key + "|t1",) if name == "t1" else (key + "|today_rem", key + "|today")
                current = self.db.find_compensation_by_intent(*intents) or current
            if current or data:
                children[name] = current.model_dump() if current else data
        queued = children.get("t1")

        def with_deferred(receipt):
            for name, comp in children.items():
                active = comp["status"] in ("queued", "processing", "resting_limit")
                receipt[name + "_queued_quantity"] = comp["quantity"] if active else 0
                receipt[name + "_compensation"] = comp
            if original := receipt.get("compensation"):
                current = self.db.get_compensation_order(original["id"])
                if current:
                    receipt.update(compensation=current.model_dump(),
                                   queued=current.status in ("queued", "processing", "resting_limit"))
            return receipt

        live = self.db.find_orders_by_idempotency_prefix(key + "|twleg|", strict=True)
        if live:
            immediate = max(0, (quantity or 0) - (queued or {}).get("quantity", 0))
            requested = int((saved or {}).get("requested_quantity") or immediate or sum(o.quantity for o in live))
            receipt = self._manual_split_receipt([self._build_manual_idempotent_replay(o) for o in live], requested)
            receipt["split_orders"] = [o.model_dump() for o in live]
            if children.get("today"):
                receipt["failed_quantity"] = max(0, receipt["failed_quantity"] - children["today"]["quantity"])
                receipt["partial_failure"] = bool(receipt["failed_quantity"] and receipt["sent_quantity"])
                if not receipt["failed_quantity"] and not receipt["unknown"]:
                    receipt.pop("message", None)
            return with_deferred(receipt)
        if saved is not None:
            oid = (saved.get("order") or {}).get("id")
            if oid and not (saved.get("split_results") or saved.get("split_orders") or saved.get("partial_failure")):
                row = self.db.get_order_by_id(oid)
                if row:
                    return with_deferred(self._build_manual_idempotent_replay(row))
            return with_deferred({**saved, "idempotent_replay": True})
        existing = self.db.find_order_by_idempotency_key(key)
        if existing:
            return with_deferred(self._build_manual_idempotent_replay(existing))
        if (deferred and deferred.get("kind") == "manual_bot") or queued:
            receipt = {**((deferred or {}).get("result") or {}), "idempotent_replay": True}
            if queued:
                receipt["compensation"] = queued
            return with_deferred(receipt)
        return None

    def _manual_bot_queue_receipt(
        self,
        bot: BotConfig,
        action: str,
        quantity: Optional[int],
        eff_idem: Optional[str],
        *,
        t1_locked: bool = False,
        deferred_plan: Optional[dict] = None,
    ) -> tuple[QueuedCompensationOrder, dict[str, Any]]:
        """Wave 2 (A9/A3): queue a one-tap bot order for the next open (off-hours) or the next 09:00 (T+0-locked
        shares). A manual intent: re-placed every real trading day until filled / cancelled, at most 30 days."""
        act = (action or "").upper()
        session = self.get_market_session()
        if deferred_plan:
            ref = deferred_plan["limit_price"]
        else:
            q = self.broker.get_quote(bot.symbol)
            ref = float(q.extended_price or 0.0) if (not session.is_rth and q.extended_price and not q.is_override) else 0.0
            ref = ref or float(q.price or 0.0) or float(q.prev_close or 0.0)
        if act == "BUY":
            if bot.buy_paused:
                raise ValueError("機器人已停止加碼（只賣不買），請先恢復加碼再買進")
            next_tr = next((t for t in bot.tranches if t.status == "waiting"), None)
            qty = int(quantity) if quantity is not None else (
                max(self._remaining_tranche_shares(bot, next_tr), 1) if next_tr else 1
            )
            if qty <= 0:
                raise ValueError("買進股數必須大於 0")
        else:
            if bot.total_shares <= 0:
                raise ValueError("目前持倉為 0，無法賣出")
            if quantity is None:
                # Manual sell-all keeps the existing rule: go sell-only first (no re-buy on the way down)
                bot = self._halt_bot_buys(bot, "手動全部賣出（預約開盤），停止加碼並撤銷在途買單")
                self.db.cancel_compensation_orders_for_bot(bot.id, "手動全部賣出（預約開盤），取消排隊買進補償", action="BUY")
                qty = self._get_free_bot_sell_shares(bot, t1=False)
            else:
                qty = int(quantity)
            if qty <= 0:
                raise ValueError("目前所有持股皆有在途賣單（或撤單尚待券商確認），無可預約賣出股數")
        if deferred_plan:
            tgt = deferred_plan["target_et_date"]
        elif t1_locked:
            tgt = self._next_real_trading_date(date.fromisoformat(session.et_date_str)).isoformat()
        else:
            tgt = target_trading_date_for_session(session, self.market) or session.et_date_str
        kind = (deferred_plan or {}).get("order_type") or ("MKT" if act == "BUY" else "LMT")
        sched = (spot_receipt.tw_scheduled_open(
            session.et_date_str, tgt, "09:00")
            if self.market == "TW" else session.next_rth_exec_tw)
        cid = (deferred_plan or {}).get("comp_id") or f"comp-{uuid.uuid4().hex[:8]}"
        settings = self.db.get_settings()
        comp = QueuedCompensationOrder(
            id=cid,
            source="bot",
            bot_id=bot.id,
            bot_name=bot.name,
            symbol=bot.symbol,
            action="BUY" if act == "BUY" else "SELL",
            order_type=kind,
            leg_type="manual_bot",
            leg_index=0,
            cycle_count=bot.cycle_count,
            quantity=qty,
            original_trigger_price=round(ref, 2) if ref > 0 else 0.01,
            max_chase_pct=settings.max_buy_gap_chase_pct,
            cap_mode="ref_plus_pct" if act == "BUY" else "fixed",
            slippage_limit_pct=bot.slippage_limit_pct,
            tif=(deferred_plan or {}).get("tif") or self._default_tif(),
            reason=deferred_plan["reason"] if deferred_plan else (
                f"手動一鍵{'加碼' if act == 'BUY' else '賣出'}（"
                + ("今日買進股數依 T+1 規定次一交易日 09:00 自動出場" if t1_locked else f"{session.label_zh}，排入開盤補償佇列")
                + "）"
            ),
            queued_session=session.session,
            scheduled_open_tw=sched,
            target_et_date=tgt,
            intent_id=eff_idem if eff_idem and (t1_locked or deferred_plan) else cid,
            # Independent lots were never submitted as part of the first order.
            rolled_order_ids=[],
            min_sell_floor_price=(deferred_plan or {}).get("min_sell_floor_price"),
            intent_days_used=0,
            intent_max_days=MANUAL_INTENT_MAX_DAYS,
            intent_origin_date=tgt,
            wait_code="t1_locked" if t1_locked else "market_closed",
            created_at=utc_now_iso(),
        )
        if self.market == "TW" and deferred_plan:
            spot_receipt.schedule_tw_comp(comp, session)
            sched = comp.scheduled_open_tw
        res = {
            "event": "compensation_queued",
            "queued": True,
            "compensation": comp.model_dump(),
            "message": (
                f"已排入開盤補償佇列：{bot.symbol} {'買進' if act == 'BUY' else '賣出'} {qty:,} 股（{sched}，"
                f"最長 {MANUAL_INTENT_MAX_DAYS} 個交易日有效）"
            ),
        }
        return comp, res

    def _queue_manual_bot_order(self, bot, action, quantity, eff_idem, *, t1_locked=False, deferred_plan=None):
        comp, res = self._manual_bot_queue_receipt(
            bot, action, quantity, eff_idem, t1_locked=t1_locked, deferred_plan=deferred_plan)
        with self.db.atomic():
            if deferred_plan and (digest := deferred_plan.get("account_digest")):
                for cid in (comp.id, comp.intent_id):
                    if self.db.get_kv("comp_acct:" + cid) not in (None, digest):
                        raise ValueError("預約賣出帳戶與原委託不符，請核對帳戶。")
                    self.db.set_kv("comp_acct:" + cid, digest)
            self.db.save_compensation_order(comp)
            if eff_idem:
                self.db.save_idempotency_result(eff_idem, {"kind": "manual_bot", "result": res})
        self._emit("compensation_queued", comp.model_dump())
        return res

    def place_manual_bot_order(
        self,
        bot_id: str,
        action: str,
        quantity: Optional[int] = None,
        idempotency_key: Optional[str] = None,
        *,
        sell_ratio_pct: Optional[float] = None,
        budget_usd: Optional[float] = None,
    ) -> dict[str, Any]:
        eff_idem = (idempotency_key or "").strip() or None
        with self._mutation_lock("place_manual_bot_order"):
            self._flush_unsent_rollbacks()
            if eff_idem:
                replay = self._manual_bot_replay(eff_idem, quantity)
                if replay is not None:
                    return replay
            if self.is_kill_switch_active():
                raise ValueError("全域急停（Kill Switch）已開啟，請先解除急停")
            bot = self.db.get_bot(bot_id)
            if not bot:
                raise ValueError("機器人不存在")
            if self._must_queue_for_rth() and not bot.custom_etf_id:
                # Wave 2 (A9): an off-hours one-tap bot order is never rejected — it joins the open queue
                return self._queue_manual_bot_order(bot, action, quantity, eff_idem)
            if self._must_queue_for_rth():
                raise ValueError(
                    "目前非台股交易時段（交易日 08:30–13:30），自組 ETF 機器人請於交易時段內執行手動一鍵下單"
                    if self.market == "TW"
                    else "目前非美股正規盤時段，自組 ETF 機器人請於開盤後執行手動一鍵下單"
                )
            if bot.custom_etf_id:
                return self._place_manual_etf_bot_order(bot, action, quantity, sell_ratio_pct, budget_usd, eff_idem)
            if sell_ratio_pct is not None or budget_usd is not None:
                raise ValueError("按比例賣出與按金額買進僅適用自組 ETF 機器人，普通股票請指定股數")
            q = self.broker.get_quote(bot.symbol)
            q_ok = self._is_quote_tradable(q, require_rth_ready=True) or (
                action != "BUY" and self._is_quote_exit_tradable(q)  # Wave 1 (5): manual exit on a no-print symbol
            )
            if not q_ok:
                raise ValueError(f"即時報價暫時無法取得、尚未開盤成交或標的暫停交易，{self._strict_acct_zh()}禁止送單")

            if action == "BUY":
                next_tr = next((t for t in bot.tranches if t.status == "waiting"), None)
                # P1-14 & P0-2: Deduct BOTH filled shares AND open sibling BUY orders for this tranche!
                default_qty = (
                    max(self._remaining_tranche_shares(bot, next_tr), 1)
                    if next_tr
                    else 1
                )
                qty = quantity if quantity is not None else default_qty
                if qty <= 0:
                    raise ValueError("買進股數必須大於 0")
                if self._disposition_blocks_buy(bot.symbol, qty):
                    # Wave 2 (A4): needs prepayment -> keep the intent queued (never reserve_earmarking)
                    q_res = self._queue_manual_bot_order(bot, "BUY", qty, eff_idem)
                    comp_d = self.db.get_compensation_order(q_res["compensation"]["id"])
                    if comp_d is not None:
                        comp_d.wait_code = "disposition_buy_hold"
                        # The real reason is the prepayment hold, not "off-hours / open queue"
                        comp_d.reason = f"手動一鍵加碼（{bot.symbol} 為需預收款之處置股，暫停買進並保留意圖，解除處置後自動執行）"
                        self.db.save_compensation_order(comp_d)
                    self._sync_bot_disposition_hold(bot, True)
                    return {**q_res, "message": f"{bot.symbol} 為需預收款之處置股，暫停買進並保留意圖，解除處置後自動執行"}
                lmt = self._round_market_price(
                    q.price * (1.0 + bot.slippage_limit_pct / 100.0),
                    bot.symbol,
                    "up",
                    clamp_limits=True,
                    clamp_action="BUY",
                )
                _, _, other_open_buy_gross = self._get_buy_reservations()
                fees = self._calc_fees(
                    "BUY", qty, lmt, extra_monthly_vol_usd=other_open_buy_gross, symbol=bot.symbol
                )
                gate = self._evaluate_buy_cash_gate(
                    fees.buy_cash_reserve_net,
                    candidate_gross_usd=fees.gross_order_value_usd,
                    force_refresh_broker=True,
                    respect_fail_cache=False,
                    symbol=bot.symbol,
                    notify_on_block=True,
                )
                if not gate["allowed"]:
                    raise ValueError(str(gate["reason"]))
                tw_plan = self._optimize_tw_legs("BUY", qty, lmt, bot.symbol)
                tw_legs = tw_plan.get("legs") or [{"quantity": qty, "order_lot": "US"}]
                if self.market == "TW" and len(tw_legs) > 1:
                    leg_results: list[dict[str, Any]] = []
                    for li, leg in enumerate(tw_legs):
                        bot_cur = self.db.get_bot(bot.id) or bot
                        tr_cur = (
                            next((t for t in bot_cur.tranches if t.index == next_tr.index), None)
                            if next_tr is not None
                            else None
                        )
                        leg_qty = int(leg["quantity"])
                        leg_lot = str(leg.get("order_lot") or "IntradayOdd")
                        sub_idem = f"{eff_idem}|twleg|{li}" if eff_idem else None
                        sub_note = f"手動一鍵加碼（台股分筆送單 {li + 1}/{len(tw_legs)} · {'整股' if leg_lot == 'Common' else '零股'} {leg_qty} 股）"
                        sub_res = self._execute_buy(
                            bot_cur, tr_cur, leg_qty, lmt, sub_note, idempotency_key=sub_idem
                        )
                        leg_results.append(sub_res)
                        if li == 0 and sub_res.get("event") == "buy_blocked_insufficient_cash":
                            raise ValueError(str(sub_res.get("reason") or "防違約安全閘門攔截買進"))
                        if not spot_receipt.accepted_leg(sub_res):
                            break
                    res = self._manual_split_receipt(leg_results, qty)
                else:
                    res = self._execute_buy(
                        bot, next_tr, qty, lmt, "手動一鍵加碼", idempotency_key=eff_idem
                    )
                    res = self._manual_leg_receipt(res)
                    if isinstance(res, dict) and res.get("event") == "buy_blocked_insufficient_cash":
                        raise ValueError(str(res.get("reason") or "防違約安全閘門攔截買進"))
                if eff_idem and isinstance(res, dict) and res.get("event") not in (
                    "broker_unhealthy_alert",
                    "broker_unhealthy_suppressed",
                    "blocked_kill_switch",
                    "buy_blocked_insufficient_cash",
                    "order_rejected",
                ):
                    self.db.save_idempotency_result(
                        eff_idem, {"kind": "manual_bot", "result": res}
                    )
                return res

            # P0-5: Manual bot SELL MUST deduct all in-flight SELL orders; for sell-all, cancel open sells FIRST!
            if bot.total_shares <= 0:
                raise ValueError("目前持倉為 0，無法賣出")
            if quantity is None:
                # P1-12: Selling all shares cancels BOTH open SELL AND open BUY orders/comps for this bot!
                # The user is exiting: go sell-only, or the bot re-buys on the way down while the exit is still
                # working (and auto-starts a new cycle once flat). Re-enabled explicitly via `buy_paused=False`.
                bot = self._halt_bot_buys(bot, "手動全部賣出，停止加碼並撤銷在途買單")
                self._withdraw_bot_staged_orders(bot, "手動全部停利，先撤銷所有預掛買賣單")
                self.db.cancel_compensation_orders_for_bot(bot.id, "手動全部停利，先取消排隊買賣補償單")
                for o in self.db.list_open_orders():
                    if o.bot_id == bot.id:
                        self._request_cancel_order(o, "手動全部停利，先撤銷既有在途委託")
                bot = self.db.get_bot(bot.id) or bot

            free_sell = self._get_free_bot_sell_shares(bot)
            t0_lock_bot = self._t0_locked(bot_id=bot.id) if self.market == "TW" else 0
            free_incl_t0 = self._get_free_bot_sell_shares(bot, t1=False)
            want_qty = free_incl_t0 if quantity is None else int(quantity)
            if quantity is not None and quantity <= 0:
                raise ValueError("賣出股數必須大於 0")
            if quantity is not None and quantity > free_incl_t0:
                raise ValueError(
                    f"欲賣出 {quantity} 股超過可賣股數 {free_incl_t0} 股（已扣除在途賣單），禁止超賣"
                )
            t1_deferred = 0
            if self.market == "TW" and t0_lock_bot > 0 and want_qty > free_sell:
                t1_deferred = want_qty - free_sell
                if free_sell <= 0:
                    return self._queue_manual_bot_order(
                        bot, "SELL", t1_deferred, f"{eff_idem}|t1" if eff_idem else None, t1_locked=True
                    )
            if free_sell <= 0:
                raise ValueError(
                    "目前所有持股皆有在途賣單（或撤單尚待券商確認），請待既有賣單撤銷確認後再操作，避免超賣！"
                )
            qty = min(want_qty, free_sell)

            lmt = self._round_market_price(
                q.price * (1.0 - bot.slippage_limit_pct / 100.0),
                bot.symbol,
                "down",
                clamp_limits=True,
                clamp_action="SELL",
            )
            tw_plan = self._optimize_tw_legs("SELL", qty, lmt, bot.symbol)
            tw_legs = tw_plan.get("legs") or [{"quantity": qty, "order_lot": "US"}]
            deferred_plan = None
            if t1_deferred or (self.market == "TW" and len(tw_legs) > 1):
                today = date.fromisoformat(self.get_market_session().et_date_str)
                key = eff_idem or f"manual-{uuid.uuid4().hex}"
                deferred_plan = dict(bot_id=bot.id, symbol=bot.symbol, cycle_count=bot.cycle_count,
                                     key=key, idempotency_key=key, intent_id=key + "|t1", today_intent_id=key + "|today_rem",
                                     t1_rem_qty=t1_deferred, today_rem_qty=0, limit_price=lmt,
                                     order_type="LMT", tif=self._default_tif(), min_sell_floor_price=None,
                                     target_et_date=self._next_real_trading_date(today).isoformat(),
                                     reason="手動一鍵賣出（今日買進股數依 T+1 規定次一交易日 09:00 自動出場）")
            if self.market == "TW" and len(tw_legs) > 1:
                leg_results = []
                for li, leg in enumerate(tw_legs):
                    deferred_plan["today_rem_qty"] = sum(int(x["quantity"]) for x in tw_legs[li + 1:])
                    bot_cur = self.db.get_bot(bot.id) or bot
                    leg_qty = int(leg["quantity"])
                    leg_lot = str(leg.get("order_lot") or "IntradayOdd")
                    sub_idem = f"{deferred_plan['key']}|twleg|{li}"
                    sub_note = f"手動一鍵賣出（台股分筆送單 {li + 1}/{len(tw_legs)} · {'整股' if leg_lot == 'Common' else '零股'} {leg_qty} 股）"
                    sub_res = self._execute_sell(
                        bot_cur, None, leg_qty, lmt, sub_note, q, idempotency_key=sub_idem, deferred_plan=deferred_plan
                    )
                    leg_results.append(sub_res)
                    if not spot_receipt.accepted_leg(sub_res):
                        if deferred_plan.get("last_accepted_order_id") and not sub_res.get("order"):
                            # A pre-submit gate can refuse leg 1 before its draft exists.
                            # Report that leg as unsent, retaining only the accepted sale's T+1.
                            with self.db.atomic():
                                anchor = "deferred_t1_plan:" + deferred_plan["last_accepted_order_id"]
                                if raw := self.db.get_kv(anchor):
                                    saved_plan = json.loads(raw)
                                    saved_plan.update(today_rem_qty=0, today_receipt=None)
                                    self.db.set_kv(anchor, json.dumps(saved_plan, ensure_ascii=False))
                        break
                    deferred_plan["last_accepted_order_id"] = sub_res["order"]["id"]
                res = self._manual_split_receipt(leg_results, qty)
            else:
                res = self._execute_sell(
                    bot, None, qty, lmt, "手動一鍵賣出", q,
                    idempotency_key=deferred_plan["key"] if deferred_plan else eff_idem, deferred_plan=deferred_plan
                )
                res = self._manual_leg_receipt(res)
            if deferred_plan and deferred_plan.get("order_id"):
                today_order = self.db.get_order_by_id(deferred_plan["order_id"])
                if today_order:
                    self._resolve_deferred_t1(today_order)
                queued = self.db.get_idempotency_result(deferred_plan["idempotency_key"] + "|t1")
                if queued:
                    res.update(t1_queued_quantity=t1_deferred, t1_compensation=queued["result"]["compensation"])
            if eff_idem and isinstance(res, dict) and res.get("event") not in (
                "broker_unhealthy_alert",
                "broker_unhealthy_suppressed",
                "blocked_kill_switch",
                "order_rejected",
            ):
                self.db.save_idempotency_result(
                    eff_idem, {"kind": "manual_bot", "result": res}
                )
            return res

    # ---------- Direct Manual Spot Buy / Sell ----------

    def preview_spot_order(
        self,
        req: SpotOrderRequest,
        exclude_comp_id: Optional[str] = None,
        *,
        exclude_comp_ids: Optional[set[str]] = None,
        force_refresh_broker: bool = False,
        respect_fail_cache: bool = True,
        read_only: bool = True,
        mkt_reserve_price: Optional[float] = None,
        spot_session: Optional[MarketSessionInfo] = None,
        will_queue: Optional[bool] = None,
    ) -> dict[str, Any]:
        sym = self._validate_symbol_for_market(req.symbol)
        eff_tif: TifType = self._normalize_tif_for_market(req.tif)
        spot_session = spot_session or self.get_market_session()
        if req.action == "BUY":
            self._check_tw_immediate_tif(eff_tif, req.quantity, spot_session)
        quote = self.broker.get_quote(sym)
        if will_queue is None:
            will_queue = bool(req.queue_for_open or self._must_queue_for_rth(spot_session) or
                              (self.market == "TW" and getattr(spot_session, "is_preopen_auction", False)
                               and req.order_type == "MKT"))
        protective = (self.market == "TW" and req.order_type == "MKT" and not will_queue and
                      (req.quantity % 1000 or getattr(spot_session, "is_closing_auction", False)))
        if protective:
            unit_price = self._tw_protective_limit(sym, req.action, req.quantity, quote.price)
            if unit_price <= 0:
                raise ValueError("無法計算台股零股／收盤集合競價之保護限價，請改用限價 ROD（未送出）")
        elif req.order_type == "MKT" or not req.limit_price or req.limit_price <= 0:
            # P1-5 / P0-7: TW in-session MKT BUY reserves cash at today's CONTRACT limit_up;
            # off-hours queued MKT BUY (both TW & US) reserves at `_queued_mkt_buy_reserve_price`!
            if req.action == "BUY" and req.order_type == "MKT":
                prev_sess = spot_session or self.get_market_session()
                prev_will_queue = bool(
                    req.queue_for_open
                    or self._must_queue_for_rth(prev_sess)
                    or (self.market == "TW" and getattr(prev_sess, "is_preopen_auction", False))
                )
                if mkt_reserve_price is not None and mkt_reserve_price > 0:
                    unit_price = float(mkt_reserve_price)
                elif prev_will_queue:
                    prev_ref = (
                        float(quote.extended_price)
                        if (not prev_sess.is_rth and not quote.is_override and quote.extended_price and quote.extended_price > 0)
                        else float(quote.price or 0.0)
                    )
                    unit_price = self._queued_mkt_buy_reserve_price(sym, prev_ref)
                elif self.market == "TW":
                    unit_price = self._tw_mkt_buy_reserve_price(sym, float(quote.price or 0.0))
                else:
                    unit_price = quote.price
                if self.market == "TW" and unit_price <= 0:
                    raise ValueError(
                        f"無法取得 {sym} 今日合約漲停價（無漲跌幅限制或合約尚未更新），台股市價買單無法安全圈存資金，請改用限價單"
                    )
            else:
                unit_price = quote.price
        else:
            # P2-12: Snap LMT preview price to valid TW tick without mutating user's limit against daily band!
            unit_price = self._round_market_price(
                float(req.limit_price),
                sym,
                "down" if req.action == "BUY" else "up",
                clamp_limits=False,
            )
        if self.market == "TW" and req.action == "SELL" and req.order_type == "LMT" and not will_queue:
            ld, lu = self._get_tw_price_limits(sym)
            will_queue = bool((ld and unit_price < ld) or (lu and unit_price > lu))
        plan = spot_receipt.sell_plan(self, req, sym, eff_tif, spot_session, will_queue, exclude_comp_id)
        if req.action == "SELL" and plan["sufficient_shares"]:
            self._check_tw_immediate_tif(eff_tif, req.quantity, spot_session)
        if plan["t1_deferred_quantity"] and plan["immediate_quantity"] % 1000 and req.order_type == "MKT":
            unit_price = self._tw_protective_limit(sym, req.action, plan["immediate_quantity"], quote.price)
            if unit_price <= 0:
                raise ValueError("無法計算台股零股保護限價，未送出本日委託。")
        all_res_prev, _, open_gross, us_book = self._buy_reservation_details(
            exclude_comp_id=exclude_comp_id,
            exclude_comp_ids=exclude_comp_ids,
            read_only=read_only,
        )
        other_open_buy_gross = open_gross if req.action == "BUY" else 0.0
        fees = self._calc_fees(
            req.action,
            req.quantity,
            unit_price,
            extra_monthly_vol_usd=other_open_buy_gross,
            symbol=sym,
            order_type=req.order_type,
            tif=eff_tif,
        )
        pools = self.db.get_pools()
        free_cash = round(max(pools.broker_cash_usd - all_res_prev, 0.0), 2)
        fees = spot_receipt.split_fees(self, fees, plan, req, sym, unit_price, eff_tif)
        held_avg_cost = plan["held_avg_cost"]

        buy_gate: Optional[dict[str, Any]] = None
        if req.action == "BUY":
            buy_gate = self._evaluate_buy_cash_gate(
                fees.buy_cash_reserve_net,
                candidate_gross_usd=fees.gross_order_value_usd,
                exclude_comp_id=exclude_comp_id,
                exclude_comp_ids=exclude_comp_ids,
                force_refresh_broker=force_refresh_broker,
                respect_fail_cache=respect_fail_cache,
                symbol=sym,
                notify_on_block=False,
                read_only=read_only,
                reserve_active_bots=True,
            )
            eff_free_cash = float(buy_gate["effective_free_cash_usd"])
            sufficient_funds = bool(buy_gate["allowed"])
            buf_pct = max(float(buy_gate.get("buy_cash_buffer_pct") or 0.0), 0.0)
            if buy_gate.get("block_code") in ("balance_unavailable", "cash_mismatch") or unit_price <= 0:
                max_buyable = 0
            else:
                # P3-2: Exact binary-search over `_calc_fees` (handles $50k overflow tier & buffer accurately!)
                max_buyable = self._calc_max_buyable_shares(
                    unit_price=unit_price,
                    eff_free_cash=eff_free_cash,
                    buf_pct=buf_pct,
                    other_open_buy_gross=other_open_buy_gross,
                    symbol=sym,
                    tif=eff_tif,
                    us_book=us_book,
                )
        else:
            eff_free_cash = free_cash
            sufficient_funds = True
            max_buyable = self._calc_max_buyable_shares(
                unit_price=unit_price,
                eff_free_cash=free_cash,
                buf_pct=0.0,
                other_open_buy_gross=0.0,
                symbol=sym,
                tif=eff_tif,
            )

        required = buy_gate["required_net_usd"] if buy_gate else None
        remaining_cash = cents(eff_free_cash, -required if required is not None else fees.cash_delta_usd)
        est_realized_pnl: Optional[float] = None
        if req.action == "SELL" and req.quantity > 0:
            pos = self.db.get_manual_position(sym)
            if pos and (pos.total_cost_basis > 0 or held_avg_cost > 0):
                sold_cost = (allocate(pos.total_cost_basis, req.quantity, pos.shares)
                             if pos.total_cost_basis > 0 and pos.shares > 0 else allocate(held_avg_cost, req.quantity))
                est_realized_pnl = cents(fees.cash_delta_usd, -sold_cost)

        return {
            "symbol": sym,
            "quote": quote.model_dump(),
            "fees": fees.model_dump(),
            **({"buy_cash_reserve_net": fees.buy_cash_reserve_net} if not read_only else {}),
            "broker_cash_usd": eff_free_cash,
            "local_free_cash_usd": (
                float(buy_gate["local_free_cash_usd"]) if buy_gate is not None else free_cash
            ),
            "effective_free_cash_usd": eff_free_cash,
            "broker_available_cash_usd": (
                buy_gate.get("broker_available_cash_usd") if buy_gate is not None else None
            ),
            "effective_required_usd": (
                buy_gate.get("effective_required_usd")
                if buy_gate is not None
                else fees.net_settlement_usd
            ),
            "active_bots_reserve_usd": (
                float(buy_gate.get("active_bots_waiting_usd", 0.0)) if buy_gate is not None else 0.0
            ),
            "protect_active_bot_reserve": bool(self.db.get_settings().protect_active_bot_reserve),
            "anti_default_block_code": (
                buy_gate.get("block_code", "") if buy_gate is not None else ""
            ),
            "anti_default_block_reason": (
                buy_gate.get("reason", "") if buy_gate is not None else ""
            ),
            "total_broker_cash_usd": pools.broker_cash_usd,
            "remaining_cash_after_usd": remaining_cash,
            **plan,
            "sufficient_funds": sufficient_funds,
            "estimated_realized_pnl_usd": est_realized_pnl,
            "buy_cash_reserve_usd": required,
            "max_buyable_shares": max_buyable,
        }

    def _build_spot_idempotent_replay(self, existing_ord: OrderRecord) -> dict[str, Any]:
        """P1-1 (Round 5): Replay spot order strictly by live DB status:
        - `rejected` -> raise ValueError (HTTP 400, NEVER 200!)
        - `pending_submit` / `unknown` / `needs_review` -> unknown=True (HTTP 400 outcome unknown, NEVER filled!)
        - `filled` -> filled=True (200)
        - `cancelled` -> cancelled=True, filled=False, submitted=False (200, NEVER filled!)
        - `submitted` / `partially_filled` / `cancel_pending` -> submitted=True, filled=False (200)
        """
        st = existing_ord.status
        if st == "rejected":
            raise ValueError(
                f"先前同識別碼委託已遭券商拒單：{existing_ord.note or '請調整條件後重新下單'}"
            )
        pools_cash = self.db.get_pools().broker_cash_usd
        if st in ("pending_submit", "unknown", "needs_review"):
            return {
                "queued": False,
                "submitted": True,
                "unknown": True,
                "filled": False,
                "message": (
                    f"委託結果不明（目前狀態：{dict(pending_submit='待確認送單', unknown='狀態不明', needs_review='待人工核對')[st]}，可能已送至券商但本機寫入未完成），"
                    f"已鎖定待對帳確認，請先檢查{self._broker_check_hint()}，切勿重複送單"
                ),
                "order": existing_ord.model_dump(),
                "broker_cash_usd": pools_cash,
                "idempotent_replay": True,
            }
        if st == "filled":
            return {
                "queued": False,
                "submitted": False,
                "unknown": False,
                "filled": True,
                "order": existing_ord.model_dump(),
                "broker_cash_usd": pools_cash,
                "idempotent_replay": True,
            }
        if st == "cancelled":
            return {
                "queued": False,
                "submitted": False,
                "unknown": False,
                "filled": False,
                "cancelled": True,
                "order": existing_ord.model_dump(),
                "broker_cash_usd": pools_cash,
                "idempotent_replay": True,
            }
        return {
            "queued": False,
            "submitted": True,
            "unknown": False,
            "filled": False,
            "order": existing_ord.model_dump(),
            "broker_cash_usd": pools_cash,
            "idempotent_replay": True,
        }

    def place_spot_order(
        self,
        req: SpotOrderRequest,
        bypass_rth_queue: bool = False,
        comp_id: Optional[str] = None,
        idempotency_key: Optional[str] = None,
        *,
        exclude_comp_ids: Optional[set[str]] = None,
        mkt_reprice_anchor_price: Optional[float] = None,
        reprice_attempts: int = 0,
        _split_leg: bool = False,
        _split_day: str = "",
        orig_order_type: Optional[str] = None,
    ) -> dict[str, Any]:
        requested_order_type = orig_order_type or req.order_type
        eff_idem = (idempotency_key or req.idempotency_key or "").strip() or None
        with self._mutation_lock("place_spot_order"):
            self._flush_unsent_rollbacks()
            if eff_idem and not _split_leg:
                replay = spot_receipt.replay_order(self, eff_idem, req.quantity)
                if replay:
                    return replay
            settings = self.db.get_settings()
            if self.is_kill_switch_active(settings):
                raise _KillSwitchBlockedOrder("全域急停（Kill Switch）已開啟，請先解除急停再下單")
            if req.quantity <= 0:
                raise ValueError("委託股數必須為大於 0 的整數")

            # P1-8: Enforce US vs Taiwan market order rules
            eff_tif: TifType = self._normalize_tif_for_market(req.tif)
            if self.market != "TW" and self.broker.broker_type in ("shioaji_sim", "shioaji_live"):
                if eff_tif == "ATC" and req.order_type == "MKT":
                    raise ValueError("永豐美股收盤價委託（ATC）僅支援限價單 LMT")

            # P1-12: NEVER silently replace missing LMT price with market price!
            if req.order_type == "LMT" and (req.limit_price is None or req.limit_price <= 0):
                raise ValueError("限價單（LMT）必須填入大於 0 的限價，不可留空送出")

            sym = self._validate_symbol_for_market(req.symbol)
            spot_session = self.get_market_session()
            if _split_day:
                spot_receipt.require_split_session(
                    spot_session, _split_day, req.order_type, eff_tif, orig_order_type=requested_order_type)
            self._check_tw_immediate_tif(eff_tif, req.quantity, spot_session)
            preopen_spot = bool(self.market == "TW" and getattr(spot_session, "is_preopen_auction", False))
            will_queue_spot = (not bypass_rth_queue) and (
                req.queue_for_open
                or self._must_queue_for_rth(spot_session)
                or (preopen_spot and req.order_type == "MKT")
            )
            # Off-hours US Shioaji BUY MKT is allowed: queued with cap_mode='best_open' and executed at open as
            # a marketable protective LMT (never raw MKT BUY on SinoPac's API!). In-session BUY MKT stays blocked
            # even if a stale client passes queue_for_open=True.
            if (
                self.broker.broker_type in ("shioaji_sim", "shioaji_live")
                and req.action == "BUY"
                and req.order_type == "MKT"
                and (not will_queue_spot or spot_session.can_execute_rth_now)
            ):
                raise ValueError("永豐美股複委託不支援買進市價單（MKT 僅限賣出），請改用限價單 LMT")
            try:
                quote = self.broker.get_quote(sym)
            except Exception:
                if not self._is_paper_broker() and not self.broker.is_healthy():
                    raise spot_receipt.BrokerUnavailable("券商連線異常，未取得有效報價，委託尚未送出。") from None
                raise
            spot_wait_code = "preopen_wait" if (preopen_spot and req.order_type == "MKT" and will_queue_spot) else ""
            if (
                preopen_spot
                and not will_queue_spot
                and not bypass_rth_queue
                and not self._is_quote_tradable(quote, require_rth_ready=False)
            ):
                will_queue_spot = True  # B7: 08:30 pre-open has no real print -> reservation placed by the 08:30 processor
            # Wave 2 (A9): TW market order with an odd remainder or inside a call auction -> protected LMT + ROD
            protective = (self.market == "TW" and req.order_type == "MKT" and not will_queue_spot and
                          (req.quantity % 1000 or getattr(spot_session, "is_closing_auction", False) or preopen_spot))
            if protective and eff_tif in ("IOC", "FOK"):
                raise ValueError("IOC／FOK 不可改掛 ROD 保護限價，未送出委託。")
            using_quote_price = req.order_type == "MKT"
            # P2-11: In non-paper broker modes, require a fresh tradable quote for RTH/direct broker submission;
            # for off-hours next-open queuing (`will_queue_spot and not spot_session.is_rth`), allow genuine latest
            # closing quotes from Shioaji/Yahoo (rejecting halted/overrides/static placeholders) and STILL enforce the
            # 25% fat-finger collar against that closing/extended reference! Actual RTH open flush re-checks full `_is_quote_tradable`.
            req_rth_ready = bool(spot_session.is_rth and not req.queue_for_open)
            offhours_spot_queue = bool(will_queue_spot and not spot_session.is_rth)
            # Red-team P0-2: the 08:30 processor sending a reservation in the TW pre-open auction cannot have an
            # intraday-fresh quote (its timestamp is still the previous close): today's contract reference > 0
            # (paper: quote price > 0) and "not halted" is the correct readiness test there.
            preopen_bypass = bool(bypass_rth_queue and preopen_spot and not will_queue_spot)
            if using_quote_price or not self._is_paper_broker():
                if preopen_bypass:
                    try:
                        ref_pre = float(self.broker.get_reference_price(sym) or 0.0)
                    except Exception:
                        ref_pre = 0.0
                    spot_quote_ok = (not quote.is_halted) and (
                        ref_pre > 0 or (self._is_paper_broker() and float(quote.price or 0.0) > 0)
                    )
                else:
                    spot_quote_ok = (
                        self._is_quote_usable_for_offhours_planning(quote)
                        if offhours_spot_queue
                        else self._is_quote_tradable(quote, require_rth_ready=req_rth_ready)
                    )
                if not spot_quote_ok:
                    if not self._is_paper_broker() and not self.broker.is_healthy():
                        raise spot_receipt.BrokerUnavailable("券商連線異常，未取得有效報價，委託尚未送出。")
                    raise ValueError(
                        f"無法取得有效真實報價或標的暫停交易，{self._strict_acct_zh()}禁止預約下單"
                        if offhours_spot_queue
                        else f"即時報價暫時無法取得、尚未開盤成交或標的暫停交易，{self._strict_acct_zh()}禁止送單"
                    )

            raw_input_price = float(req.limit_price or 0.0)
            ccy_p = "NT$" if self.market == "TW" else "$"

            # P0-1: Run 25% Fat-Finger Collar STRICTLY on the RAW user limit input BEFORE any tick snap or band check!
            collar_ref_price = (
                float(quote.extended_price)
                if (
                    offhours_spot_queue
                    and not quote.is_override
                    and quote.extended_price
                    and quote.extended_price > 0
                )
                else float(quote.price or 0.0)
            )
            quote_valid_for_collar = collar_ref_price > 0 and (
                not quote.is_stale
                or (offhours_spot_queue and self._is_quote_usable_for_offhours_planning(quote))
            )
            if (
                req.order_type == "LMT"
                and quote_valid_for_collar
                and abs(raw_input_price - collar_ref_price) / collar_ref_price > 0.25
            ):
                dev_pct = round(abs(raw_input_price - collar_ref_price) / collar_ref_price * 100.0, 1)
                raise ValueError(
                    f"限價 {ccy_p}{raw_input_price:,.2f} 偏離 {sym} 目前市價 {ccy_p}{collar_ref_price:,.2f} 達 {dev_pct}%（逾 25% 防胖手指上限），請確認標的與價格是否輸入正確"
                )

            if self.market == "TW" and not will_queue_spot:
                auction_res = self._closing_auction_block(
                    req.order_type, eff_tif, spot_session, orig_order_type=requested_order_type)
                if auction_res is not None:
                    if req.expected_deferred_shares:
                        raise spot_receipt.OrderConflict(auction_res.message)
                    raise ValueError(auction_res.message)
            if protective:
                unit_price = self._tw_protective_limit(sym, req.action, req.quantity, quote.price)
                if unit_price <= 0:
                    raise ValueError("無法計算台股零股／收盤集合競價之保護限價，請改用限價 ROD（未送出）")
            elif using_quote_price:
                if req.action == "BUY" and (self.market == "TW" or will_queue_spot):
                    unit_price = (
                        self._queued_mkt_buy_reserve_price(sym, collar_ref_price)
                        if will_queue_spot
                        else self._tw_mkt_buy_reserve_price(sym, float(quote.price or 0.0))
                    )
                    if unit_price <= 0:
                        if self.market == "TW":
                            raise ValueError(
                                f"無法取得 {sym} 今日合約漲停價（無漲跌幅限制或合約尚未更新），台股市價買單無法安全圈存資金，請改用限價單"
                            )
                        unit_price = quote.price
                else:
                    unit_price = quote.price
            else:
                # P0-1: Tick-snap user's LMT price WITHOUT silently clamping to daily limits!
                unit_price = self._round_market_price(
                    raw_input_price,
                    sym,
                    "down" if req.action == "BUY" else "up",
                    clamp_limits=False,
                )
                # Wave 2 (A9): a limit outside today's TW band is NOT rejected — the intent is queued (up to 30 real
                # trading days) and placed as a real ROD at 08:30 on the first day the price is inside the band.
                if self.market == "TW" and not will_queue_spot and not bypass_rth_queue:
                    ld, lu = self._get_tw_price_limits(sym)
                    if (ld and ld > 0 and unit_price < ld - 1e-6) or (lu and lu > 0 and unit_price > lu + 1e-6):
                        will_queue_spot = True
                        spot_wait_code = "band_wait"

            is_direct_user_spot = comp_id is None
            preview = self.preview_spot_order(
                req.model_copy(update={"symbol": sym, "limit_price": unit_price, "tif": eff_tif}),
                exclude_comp_id=comp_id,
                exclude_comp_ids=exclude_comp_ids,
                force_refresh_broker=(req.action == "BUY" and is_direct_user_spot),
                respect_fail_cache=(not is_direct_user_spot),
                read_only=False,
                spot_session=spot_session, will_queue=will_queue_spot,
                mkt_reserve_price=(unit_price if (using_quote_price and req.action == "BUY" and (self.market == "TW" or will_queue_spot)) else None),
            )
            # Wave 2 (A4): disposition stock needing prepayment -> the buy intent waits (never reserve_earmarking)
            if (
                req.action == "BUY"
                and self.market == "TW"
                and not bypass_rth_queue
                and self._disposition_blocks_buy(sym, int(req.quantity))
            ):
                will_queue_spot = True
                spot_wait_code = "disposition_buy_hold"
            # Wave 2 (A3): TW T+0 lock — sell what is sellable now, the shares bought today wait for the next 08:30
            if not _split_leg:
                spot_receipt.check_confirmed_split(req, preview)
            if not preview["sufficient_shares"]:
                raise ValueError(preview["insufficient_shares_reason"])
            deferred = preview["t1_deferred_quantity"]
            if deferred and bypass_rth_queue:
                raise ValueError(f"今日買進股數須等到次一交易日 {spot_receipt.tw_open_time(req.order_type, eff_tif)} 才可送出。")
            immediate = req.quantity - deferred
            if deferred:
                spot_wait_code = "t1_locked"
            multi = self.market == "TW" and len(split_tw_common_odd(immediate)) > 1
            if not (will_queue_spot or multi or deferred or self._is_paper_broker()):
                try:
                    healthy = self.broker.is_healthy()
                except Exception:
                    healthy = False
                if not healthy:
                    try:
                        reason = self.broker.get_status().message
                    except Exception:
                        reason = "無法取得券商狀態"
                    raise spot_receipt.BrokerUnavailable(f"券商連線異常或降級（{reason}），暫停自動送單與同步且不累進機器人拒單次數")
            if req.action == "BUY" and not preview["sufficient_funds"] and (will_queue_spot or not multi):
                block_msg = (
                    preview.get("anti_default_block_reason")
                    or f"交割戶自由可用{'台幣' if self.currency == 'TWD' else '美元'}不足（需 {self._cur()}{preview['buy_cash_reserve_net']:,.2f}，扣除圈存後僅剩 {self._cur()}{preview['broker_cash_usd']:,.2f}）"
                )
                block_code = str(preview.get("anti_default_block_code") or "insufficient_cash")
                self._emit_buy_cash_blocked_throttled(
                    sym,
                    block_msg,
                    block_code,
                    required_net_usd=float(preview["buy_cash_reserve_net"]),
                )
                raise _InsufficientFundsBlockedOrder(block_msg, block_code=block_code)
            session = spot_session
            scheduled = None
            if self.market == "TW" and req.action == "SELL" and not will_queue_spot and immediate and not _split_leg:
                disp_ok, disp_msg = self._ensure_disposition_sell_reserve(sym, immediate)
                if not disp_ok:
                    raise _DispositionReserveFailed(
                        f"{sym} 為處置股，賣出前預收券（reserve_stock）失敗，委託未送出：{disp_msg}"
                    )
            odd_immediate = deferred and req.order_type == "MKT" and immediate % 1000
            if odd_immediate:
                unit_price = self._tw_protective_limit(sym, req.action, immediate, quote.price)
                if unit_price <= 0:
                    raise ValueError("無法計算台股零股保護限價，未送出本日委託。")
            if not will_queue_spot and immediate:
                self._assert_broker_ledger_match()
            legs = split_tw_common_odd(immediate) if multi or deferred else []
            leg_prices = [
                self._tw_odd_lot_adjusted_limit(req.action, qty, sym, unit_price, quote.price)
                if (protective or odd_immediate) and qty < 1000 else unit_price for qty, _ in legs
            ]
            if deferred:
                current = self.get_market_session()
                if (not current.can_execute_rth_now or current.et_date_str != session.et_date_str
                        or (getattr(current, "is_preopen_auction", False) and requested_order_type == "MKT")
                        or self._closing_auction_block(
                            req.order_type, eff_tif, current, orig_order_type=requested_order_type)):
                    raise spot_receipt.OrderConflict("市場時段已變更，尚未建立委託。請重新整理並確認最新的拆單計畫。")
            elif not will_queue_spot and not bypass_rth_queue and self._must_queue_for_rth(self.get_market_session()):
                raise ValueError("送單前市場已收盤，委託未送出，請重新確認後改為預約開盤")

            if will_queue_spot or deferred:
                is_manual_lmt_sell = req.action == "SELL" and req.order_type == "LMT"
                is_manual_lmt_buy = req.action == "BUY" and req.order_type == "LMT"
                # P2-2: For MKT orders (especially TW MKT BUY where `unit_price` is limit-up +10% for cash reserve),
                # measure opening gap against the actual reference/closing price (`collar_ref_price`) so +2% gap-chase
                # protection is NEVER bypassed, while keeping `budget_cap_usd` at the reserved limit-up amount!
                comp_trigger_price = (
                    round(collar_ref_price, 2)
                    if (using_quote_price and collar_ref_price > 0)
                    else unit_price
                )
                comp_id_new = f"comp-{uuid.uuid4().hex[:8]}"
                tgt_spot = preview.get("target_et_date") or target_trading_date_for_session(session, self.market) or None
                sched_spot = session.next_rth_exec_tw
                if self.market == "TW" and tgt_spot:
                    sched_spot = spot_receipt.tw_scheduled_open(
                        session.et_date_str, tgt_spot, spot_receipt.tw_open_time(requested_order_type, eff_tif))
                is_best_open_mkt = req.order_type == "MKT"
                comp = QueuedCompensationOrder(
                    id=comp_id_new,
                    intent_id=comp_id_new,
                    intent_days_used=0,
                    intent_max_days=MANUAL_INTENT_MAX_DAYS,
                    intent_origin_date=tgt_spot,
                    cap_mode="best_open" if is_best_open_mkt else "fixed",
                    wait_code=spot_wait_code,
                    source="spot",
                    bot_id=None,
                    bot_name="手動現股交易",
                    symbol=sym,
                    action=req.action,
                    order_type=req.order_type,
                    leg_type="spot",
                    leg_index=0,
                    quantity=deferred or req.quantity,
                    budget_cap_usd=preview["buy_cash_reserve_net"] if req.action == "BUY" else 0.0,
                    original_trigger_price=comp_trigger_price,
                    max_chase_pct=settings.max_buy_gap_chase_pct,
                    max_drop_pct=settings.max_sell_gap_drop_pct,
                    max_buy_limit_price=unit_price if is_manual_lmt_buy else None,
                    min_sell_floor_price=unit_price if is_manual_lmt_sell else None,
                    slippage_limit_pct=MKT_OPEN_SLIP_LADDER_PCT[0] if is_best_open_mkt else 0.3,
                    tif=eff_tif,
                    execution_mode="full_auto",
                    reason=(
                        f"手動{('買進' if req.action == 'BUY' else '賣出')}預約市價單（{sched_spot}，開盤後自動以當時最佳價成交）"
                        if is_best_open_mkt
                        else (
                            f"手動{('買進' if req.action == 'BUY' else '賣出')}{'預約委託' if self.market == 'TW' else '預約開盤補償'}（{sched_spot}）"
                        )
                    ),
                    note=req.note,
                    queued_session=session.session,
                    scheduled_open_tw=sched_spot,
                    target_et_date=tgt_spot,
                    created_at=utc_now_iso(),
                )
                check_mutation_cancelled("place_spot_queue")
                q_res = {
                    "queued": True,
                    "wait_code": spot_wait_code,
                    "intent_max_days": MANUAL_INTENT_MAX_DAYS,
                    "compensation": comp.model_dump(),
                }
                # Keep the date confirmed in a split receipt, even as the queue label rolls forward.
                if self.market == "TW" and (deferred or req.expected_target_et_date):
                    q_res["compensation"]["scheduled_open_tw"] = preview["scheduled_open_tw"]
                if deferred:
                    q_res.update(immediate_quantity=immediate, requested_quantity=req.quantity,
                                 t1_deferred_quantity=deferred, filled=False)
                    q_res["execution_summary"] = spot_receipt.summarize(
                        self, [], immediate, force_summary=True)["execution_summary"]
                with self.db.atomic():
                    self.db.save_compensation_order(comp)
                    if eff_idem:
                        self.db.save_idempotency_result(eff_idem, {"kind": "spot", "result": q_res})
                self._emit("compensation_queued", comp.model_dump())
                if not deferred or not immediate:
                    return q_res
                scheduled = q_res

            if protective or odd_immediate:
                req = req.model_copy(update={"order_type": "LMT", "limit_price": unit_price, "tif": "ROD"})
                mkt_reprice_anchor_price = quote.price
                eff_tif = "ROD"
            if multi or scheduled:
                rows, blocked = [], []
                interrupted = False
                for idx, (qty, lot) in enumerate(legs):
                    key = f"{eff_idem}|twleg|{idx}" if multi and eff_idem else eff_idem
                    note = req.note.strip()
                    if multi:
                        label = "盤中零股" if lot == "IntradayOdd" else "整股"
                        note = (note + " | " if note else "") + f"台股分筆送單 {idx + 1}/{len(legs)} ({qty:,}股·{label})"
                    child = req.model_copy(update=dict(symbol=sym, quantity=qty, limit_price=leg_prices[idx],
                                                       tif=eff_tif, note=note, queue_for_open=False, idempotency_key=key))
                    try:
                        result = self.place_spot_order(
                            child, True, comp_id, key, exclude_comp_ids=exclude_comp_ids,
                            mkt_reprice_anchor_price=mkt_reprice_anchor_price, reprice_attempts=reprice_attempts,
                            _split_leg=True, _split_day=session.et_date_str if scheduled else "",
                            orig_order_type=requested_order_type,
                        )
                        row = self.db.get_order_by_id(result["order"]["id"])
                    except Exception as exc:
                        # A dispatch can throw after PendingSubmit was committed. Never relabel that leg as blocked.
                        persisted = self.db.find_order_by_idempotency_key(key) if key else None
                        if persisted:
                            rows.append(persisted)
                        elif isinstance(exc, ValueError):
                            code = getattr(exc, "block_code", "kill_switch" if isinstance(exc, _KillSwitchBlockedOrder)
                                           else "invalid_order")
                            blocked.append(dict(quantity=qty, block_code=code, reason=str(exc)))
                            break
                        elif not rows and not scheduled:
                            raise
                        interrupted = True
                        break
                    rows.append(row)
                    if row.status in spot_receipt.UNCERTAIN or row.status in ("rejected", "cancelled"):
                        break
                # A definitively rejected first leg follows the single-leg queue
                # rejection path. Never retry a partially dispatched split.
                if (comp_id and not scheduled and len(rows) == 1
                        and rows[0].status == "rejected" and not rows[0].filled_quantity):
                    raise ValueError(rows[0].note or "券商拒絕委託")
                receipt = spot_receipt.summarize(self, rows, immediate, blocked,
                                                 force_summary=bool(scheduled or interrupted))
                if scheduled:
                    spot_receipt.include_deferred(receipt, scheduled)
                    if not rows and blocked:
                        receipt["definitely_unsent"] = True
                if interrupted:
                    receipt["message"] = spot_receipt.INTERRUPTED
                try:
                    if not scheduled and len(rows) == 1 and "execution_summary" in receipt:
                        receipt["broker_cash_usd"] = self.db.get_pools().broker_cash_usd
                    if eff_idem and (scheduled or (rows and blocked)):
                        self.db.save_idempotency_result(eff_idem, {"kind": "spot", "result": receipt})
                except Exception:
                    receipt["message"] = "委託已記錄，附註或回執更新未完成。請核對委託紀錄，切勿重複送單。"
                return receipt

            now = utc_now_iso()
            spot_actual_lot: Optional[Literal["Common", "IntradayOdd"]] = (
                ("IntradayOdd" if int(req.quantity) < 1000 else "Common")
                if self.market == "TW"
                else None
            )
            est_fees = self._calc_fees(
                req.action,
                req.quantity,
                unit_price,
                symbol=sym,
                order_type=req.order_type,
                tif=eff_tif,
                actual_order_lot=spot_actual_lot,
            )
            # A quote used for the preview is neither an execution price nor a market-sale limit.
            market_sell = req.order_type == "MKT" and req.action == "SELL"
            order = OrderRecord(
                id=f"ord-{uuid.uuid4().hex[:8]}",
                broker_order_id="",
                broker_type=self.broker.broker_type,
                bot_id=None,
                bot_name="手動現股交易",
                leg_type="spot",
                leg_index=0,
                comp_id=comp_id,
                idempotency_key=eff_idem,
                symbol=sym,
                action=req.action,
                order_type=req.order_type,
                tif=eff_tif,
                quantity=req.quantity,
                filled_quantity=0,
                cum_filled_value_usd=0.0,
                booked_fee_usd=0.0,
                limit_price=0.0 if market_sell else unit_price,
                fill_price=None,
                notional_usd=0.0 if market_sell else est_fees.gross_order_value_usd,
                fee_usd=0.0 if market_sell else est_fees.total_fees_usd,
                status="pending_submit",
                submitted_et_date=session.et_date_str,
                effective_et_date=self._effective_order_date_for_session(session),
                reprice_attempts=int(reprice_attempts or 0),
                last_reprice_at=now if int(reprice_attempts or 0) > 0 else None,
                mkt_reprice_anchor_price=(
                    round(float(mkt_reprice_anchor_price), 4)
                    if (eff_tif not in ("IOC", "FOK") and mkt_reprice_anchor_price is not None and mkt_reprice_anchor_price > 0)
                    else None
                ),
                note=req.note.strip(),
                created_at=now,
                updated_at=now,
            )
            # P0-1 / P0-2 / P1-3 / P1-5: Persist intent BEFORE _submit_order (final deadline + kill gate)
            check_mutation_cancelled("place_spot_pre_save")
            if self.is_kill_switch_active():
                raise _KillSwitchBlockedOrder("目前處於緊急急停狀態，已禁止所有手動下單")
            self.db.save_order(order)

            try:
                res = self._submit_order(
                    BrokerOrderRequest(
                        symbol=sym,
                        action=req.action,
                        quantity=req.quantity,
                        limit_price=order.limit_price,
                        order_type=req.order_type,
                        tif=eff_tif,
                    ),
                    order_id=order.id,
                    exclude_comp_id=comp_id,
                    exclude_comp_ids=exclude_comp_ids,
                    split_day=_split_day,
                    orig_order_type=requested_order_type,
                )
                evidence.record_placement(self.db, order, res)
            except spot_receipt.SplitSessionClosed:
                self._rollback_unsent_order(order.id)
                raise
            except _KillSwitchBlockedOrder as exc:
                self._rollback_unsent_order(order.id)
                raise _KillSwitchBlockedOrder(f"目前處於緊急急停狀態：{exc}") from exc
            except _InsufficientFundsBlockedOrder:
                self._rollback_unsent_order(order.id)
                raise
            except MutationCancelledError:
                self._rollback_unsent_order(order.id)
                raise
            except Exception:
                # Once dispatch may have begun the saved draft is the source of truth.
                if comp_id or _split_leg:
                    raise
                persisted = self.db.get_order_by_id(order.id)
                if not persisted:
                    raise
                receipt = spot_receipt.summarize(self, [persisted], req.quantity, force_summary=True)
                receipt["message"] = spot_receipt.INTERRUPTED
                if eff_idem:
                    try:
                        self.db.save_idempotency_result(eff_idem, {"kind": "spot", "result": receipt})
                    except Exception:
                        # The durable order still prevents duplicate dispatch on retry.
                        logger.warning("Could not cache interrupted spot receipt for %s", order.id)
                return receipt
            now_after = utc_now_iso()
            bid = (res.broker_order_id or "").strip()
            is_ambig = res.status == "unknown" or (
                res.status in ("submitted", "filled") and not bid
            )

            if is_ambig:
                order.status = "unknown"
                order.broker_order_id = bid
                order.updated_at = now_after
                order.note = f"手動{('買進' if req.action == 'BUY' else '賣出')} | {res.message}"
                ambig_res = {
                    "queued": False,
                    "submitted": True,
                    "unknown": True,
                    "filled": False,
                    "message": (
                        f"手動委託回應狀態不明（{res.message or '待對帳確認'}），"
                        f"已鎖定待對帳確認，請先檢查{self._broker_check_hint()}，切勿重複送單"
                    ),
                    "order": order.model_dump(),
                    **spot_receipt.single_leg_pricing(self, order, est_fees),
                    "broker_cash_usd": self.db.get_pools().broker_cash_usd,
                }
                with self.db.atomic():
                    self.db.save_order(order)
                    if eff_idem and not _split_leg:
                        self.db.save_idempotency_result(eff_idem, {"kind": "spot", "result": ambig_res})
                ev_u = {
                    "event": "order_unknown",
                    "order": order.model_dump(),
                    "reason": res.message or "手動委託回應不明，已鎖定待對帳確認",
                }
                self._emit("order_unknown", ev_u)
                self._push_notifications([ev_u])
                return ambig_res

            if res.status == "rejected":
                order.status = "rejected"
                order.reject_category = classify_rejection(res.message or "", getattr(res, "error_code", ""))
                order.broker_order_id = bid or f"REJ-{uuid.uuid4().hex[:6]}"
                order.updated_at = now_after
                order.note = f"手動{('買進' if req.action == 'BUY' else '賣出')} | {res.message}"
                self.db.save_order(order)
                if _split_leg:
                    return {"order": order.model_dump()}
                raise ValueError(res.message or "券商拒絕委託")

            fill_p = res.fill_price or unit_price
            fees = self._calc_fees(
                req.action,
                req.quantity,
                fill_p,
                exclude_order_id=order.id,
                symbol=sym,
                order_type=req.order_type,
                tif=eff_tif,
                actual_order_lot=spot_actual_lot,
            )
            ccy_p = "NT$" if self.market == "TW" else "$"
            note_full = (
                f"手動{('買進' if req.action == 'BUY' else '賣出')} | "
                f"手續費 {ccy_p}{fees.commission_usd:.2f}"
                + (f" + 證交稅 {ccy_p}{fees.tax_usd:.0f}" if fees.tax_usd > 0 else "")
                + (f" + TAF {self._cur()}{fees.taf_fee_usd:.2f}" if fees.taf_fee_usd > 0 else "")
                + (f" + SEC {self._cur()}{fees.sec_fee_usd:.2f}" if fees.sec_fee_usd > 0 else "")
                + f" | {'實扣' if req.action == 'BUY' or fees.net_settlement_usd < 0 else '實拿'} {ccy_p}{abs(fees.net_settlement_usd):,.2f}"
                + (f" | {req.note.strip()}" if req.note.strip() else "")
            )

            if res.status == "submitted":
                order.broker_order_id = bid
                order.status = "submitted"
                if market_sell:
                    order.note = "手動市價賣出，等待成交價格" + (f" | {req.note.strip()}" if req.note.strip() else "")
                else:
                    order.notional_usd = fees.gross_order_value_usd
                    order.fee_usd = fees.total_fees_usd
                    order.note = note_full
                order.updated_at = now_after
                pools = self.db.get_pools()
                pricing = spot_receipt.single_leg_pricing(self, order, fees)
                sub_res = {
                    "queued": False,
                    "submitted": True,
                    "unknown": False,
                    "filled": False,
                    "order": order.model_dump(),
                    **pricing,
                    "broker_cash_usd": pools.broker_cash_usd,
                }
                with self.db.atomic():
                    self.db.save_order(order)
                    if eff_idem and not _split_leg:
                        self.db.save_idempotency_result(eff_idem, {"kind": "spot", "result": sub_res})
                self._emit("order_submitted", {"order": order.model_dump(), **pricing})
                return sub_res

            # Synchronous fill -> single BEGIN IMMEDIATE transaction!
            with self.db.atomic():
                order.broker_order_id = bid
                order.status = "filled"
                order.filled_quantity = req.quantity
                order.cum_filled_value_usd = ledger_number(fill_p, req.quantity, 1, 4)
                order.fill_price = fill_p
                order.notional_usd = fees.gross_order_value_usd
                order.fee_usd = fees.total_fees_usd
                order.booked_fee_usd = fees.total_fees_usd
                order.note = note_full
                order.updated_at = now_after
                self.db.save_order(order)
                late_spot = spot_replay.before_fill(self.db, order, now_after, None)
                self.db.require_new_order_fill(
                    order_id=order.id,
                    broker_order_id=bid,
                    symbol=sym,
                    action=req.action,
                    delta_qty=req.quantity,
                    cum_filled_qty=req.quantity,
                    fill_price=fill_p,
                    notional_usd=fees.gross_order_value_usd,
                    fee_usd=fees.total_fees_usd,
                    created_at=now_after,
                    time_verified=False,
                )
                spot_res = self._apply_spot_fill(
                    order,
                    req.quantity,
                    fill_p,
                    delta_gross_usd=fees.gross_order_value_usd,
                    delta_fee_usd=fees.total_fees_usd,
                )
                if late_spot:
                    spot_replay.replay(self.db, order)
                fill_res = {
                    "queued": False,
                    "submitted": False,
                    "unknown": False,
                    "filled": True,
                    "order": order.model_dump(),
                    "fees": spot_res["fees"].model_dump(),
                    "broker_cash_usd": spot_res["broker_cash_usd"],
                }
                if eff_idem and not _split_leg:
                    self.db.save_idempotency_result(eff_idem, {"kind": "spot", "result": fill_res})
            return fill_res

    # ---------- Off-Hours Open Compensation Queue Processor ----------

    def cancel_compensation_order(self, comp_id: str) -> QueuedCompensationOrder:
        # P0-4 / P1-2: Hold _mutation_lock so cancel cannot race with compensation flush or run late after timeout!
        with self._mutation_lock("cancel_compensation_order"), self.db.atomic():
            item = self.db.get_compensation_order(comp_id)
            cancellable = item and item.status in ("queued", "resting_limit")
            if item and item.status == "processing" and (item.source == "custom_etf" or item.custom_etf_id):
                linked = self._find_existing_comp_order(item.id)
                # Retire the refill only. The broker order stays open for reconciliation.
                cancellable = not linked or (
                    item.source == "bot" and item.is_gap_fill and item.action == "BUY"
                    and linked.status in ("unknown", "needs_review"))
            if not cancellable:
                raise ValueError("找不到排隊中或掛單待機中的補償單")
            was_resting = item.status == "resting_limit"
            item.status = "cancelled_user"
            item.resolution_note = "使用者手動撤銷待機限價掛單" if was_resting else "使用者手動取消排隊"
            item.resolved_at = utc_now_iso()
            if item.source == "bot":
                if item.custom_etf_id and item.action == "BUY" and item.is_gap_fill:
                    self._cancel_etf_gap(item)
                hold_date = self._hold_bot_leg_after_user_cancel(
                    item.bot_id, item.leg_type, item.leg_index, item.cycle_count, item.symbol
                )
                if hold_date:
                    item.resolution_note += f"；機器人於 {hold_date} 交易日結束前不會自動重排此批"
            self.db.save_compensation_order(item)
            if item.source == "custom_etf" and item.action == "SELL":
                self._abort_rebalance_buys(item, item.resolved_at)
            if item.custom_etf_id:
                self._refresh_etf_bot(item.bot_id)
            self._emit("compensation_resolved", item.model_dump())
            return item

    def _find_existing_comp_order(self, comp_id: str) -> Optional[OrderRecord]:
        return self.db.find_order_by_comp_id(comp_id) or self.db.find_order_by_idempotency_key(
            f"comp:{comp_id}"
        )

    def _has_etf_basket_unclear_order(
        self, etf_id: str, basket_id: Optional[str], exclude_comp_id: str = ""
    ) -> bool:
        """Keep siblings paused across restarts and failed writes until broker reconciliation."""
        if not basket_id:
            return False
        prefix = f"comp-{basket_id}-"
        for o in self._get_etf_reserved_orders(etf_id):
            if o.status not in ("pending_submit", "unknown", "needs_review"):
                continue
            if o.id in self._unsent_rollback_queue:
                continue
            cid = o.comp_id or ""
            if cid.startswith(prefix):
                return True
            if cid:
                try:
                    sib = self.db.get_compensation_order(cid)
                    if sib is not None and sib.etf_basket_id == basket_id:
                        return True
                except Exception:
                    return True
        for p_comp in self.db.list_compensation_orders(status="processing"):
            if p_comp.id == exclude_comp_id:
                continue
            if p_comp.source == "custom_etf" and p_comp.etf_basket_id == basket_id:
                return True
        for failed in self.db.list_compensation_orders(status="failed"):
            if (failed.source == "custom_etf" and failed.etf_basket_id == basket_id
                    and failed.wait_code == "unknown_reconcile" and failed.id != exclude_comp_id):
                return True
        return False

    def _pause_remaining_etf_basket_comps(
        self,
        basket_id: Optional[str],
        exclude_comp_id: str,
        trigger_symbol: str,
        now: str,
    ) -> int:
        """Keep unsent siblings reserved until the broker resolves the ambiguous order."""
        if not basket_id:
            return 0
        cnt = 0
        active = (
            self.db.list_compensation_orders(status="queued")
            + self.db.list_compensation_orders(status="resting_limit")
        )
        for c in active:
            if c.id == exclude_comp_id:
                continue
            if c.source != "custom_etf" or c.etf_basket_id != basket_id:
                continue
            if etf_execution.cooling_down(c, self._now_utc()):
                continue
            c.wait_code = "basket_reconcile"
            c.next_retry_at = etf_execution.retry_at(self._now_utc(), 15)
            c.resolution_note = f"同籃子前序成分股（{trigger_symbol}）委託對帳中，待券商 API 確認後自動續送"
            cnt += self.db.update_compensation_order_if_status(c, c.status)
        return cnt

    def _emit_compensation_failed(
        self,
        item: QueuedCompensationOrder,
        events_out: Optional[list[dict[str, Any]]] = None,
    ) -> None:
        """Round 3 P3-1: Emit and push a Telegram-formatted alert whenever a queued/resting compensation fails."""
        ev = {
            "event": "compensation_failed",
            "symbol": item.symbol,
            "action": item.action,
            "quantity": int(item.quantity),
            "reason": item.resolution_note or "開盤補償執行失敗",
            "item": item.model_dump(),
        }
        self._emit("compensation_failed", ev)
        self._push_notifications([ev])
        if events_out is not None:
            events_out.append(ev)

    def _finalize_executed_comp_with_shortfall(
        self,
        item: QueuedCompensationOrder,
        planned_qty: int,
        sent_qty: int,
        base_desc: str,
        now: str,
        events_out: Optional[list[dict[str, Any]]] = None,
        *,
        is_unknown: bool = False,
        rem_status: Literal["queued", "resting_limit"] = "queued",
        label_prefix: str = "",
        clear_cash_deferred: bool = False,
    ) -> Optional[dict[str, Any]]:
        """P1-7, Round 2 P1-D & Round 3 P1-1/P1-2:
        Atomically finalize an executed compensation item AND (for TW partial splits only) enqueue
        at most ONE remainder compensation using deterministic ID `f"{item.id}-rem"` inside a SINGLE
        `db.atomic()` transaction. Alerts are emitted/pushed ONLY AFTER commit succeeds!
        """
        # Round 3 P1-2: Non-TW markets never split a single compensation into multiple legs -> never create remainder!
        rem_qty = (
            max(int(planned_qty) - int(sent_qty), 0)
            if (self.market == "TW" and not is_unknown and int(sent_qty) > 0)
            else 0
        )
        reject_note = ""
        delay = 0
        retry_code = ""
        if rem_qty:
            for rejected in self.db.find_orders_by_comp_id(item.id):
                if not etf_execution.rejected(rejected):
                    continue
                rejected_qty = min(rem_qty, max(rejected.quantity - rejected.filled_quantity, 0))
                if not rejected_qty:
                    continue
                cat = rejected.reject_category or classify_rejection(rejected.note)
                reject_note += f"｜拒單 {rejected_qty:,} 股（{self._reject_label(cat)}）"
                wait = etf_execution.retry_delay(item, cat)
                if wait and not rejected.user_cancel_requested:
                    delay = max(delay, wait)
                    retry_code = etf_execution.retry_code(cat)
                else:
                    rem_qty -= rejected_qty
        rem_id = f"{item.id}-rem"
        act_zh = "買進" if item.action == "BUY" else "賣出"
        prefix_zh = f"{label_prefix} " if label_prefix else ""
        created_rem_comp: Optional[QueuedCompensationOrder] = None

        with self.db.atomic():
            if rem_qty and self.db.comp_cancelled(item):
                base_desc += f"｜使用者已取消剩餘 {rem_qty:,} 股，未另排補單"
                rem_qty = 0
            if rem_qty > 0:
                existing_rem = self.db.get_compensation_order(rem_id)
                if existing_rem is None:
                    created_rem_comp = item.model_copy(
                        update={
                            "id": rem_id,
                            "quantity": rem_qty,
                            "planned_exec_qty": None,
                            "status": rem_status,
                            "cash_deferred": False,
                            "resolution_note": (
                                f"前次{prefix_zh}台股{act_zh}拆單部分送出（已送 {sent_qty:,}/{planned_qty:,} 股），補排剩餘 {rem_qty:,} 股"
                            ),
                            "created_at": now,
                            "resolved_at": None,
                        }
                    )
                    if item.custom_etf_id:
                        created_rem_comp.is_gap_fill = True
                    if item.action == "BUY" and item.budget_cap_usd > 0:
                        created_rem_comp.budget_cap_usd = etf_execution.available_budget(self, item, 0, sent_qty)
                    created_rem_comp.wait_code = retry_code
                    created_rem_comp.next_retry_at = etf_execution.retry_at(self._now_utc(), delay) if delay else None
                    if delay:
                        created_rem_comp.retry_count += 1
                    self.db.save_compensation_order(created_rem_comp)
                new_res_note = (
                    f"{base_desc}｜部分送出 {sent_qty:,}/{planned_qty:,} 股，剩餘 {rem_qty:,} 股已另排補單 ({rem_id})"
                )
            else:
                new_res_note = base_desc
            # Round 4 P3-3: Save via `model_copy` inside atomic tx so an OperationalError/rollback
            # NEVER wipes `item.planned_exec_qty` or mutates `item.status` in memory before commit!
            finalized_item = item.model_copy(
                update={
                    "resolution_note": new_res_note + reject_note, "wait_code": "",
                    "status": "executed",
                    "cash_deferred": False if clear_cash_deferred else item.cash_deferred,
                    "resolved_at": now,
                }
            )
            self.db.save_compensation_order(finalized_item)

        # Commit succeeded -> sync caller's in-memory `item`!
        item.wait_code = ""
        item.resolution_note = finalized_item.resolution_note
        item.status = finalized_item.status
        item.cash_deferred = finalized_item.cash_deferred
        item.resolved_at = finalized_item.resolved_at

        # Round 3 P1-1: Emit & push alert strictly AFTER the atomic commit succeeds!
        if created_rem_comp is not None:
            short_ev = {
                "event": "compensation_partial_shortfall",
                "symbol": item.symbol,
                "action": item.action,
                "planned_qty": int(planned_qty),
                "sent_qty": int(sent_qty),
                "shortfall_qty": rem_qty,
                "remainder_comp_id": rem_id,
                "reason": (
                    f"{prefix_zh}{item.symbol} {act_zh}補償部分送出（已送 {sent_qty:,}/{planned_qty:,} 股），"
                    f"剩餘 {rem_qty:,} 股已重排補償佇列"
                ),
            }
            self._emit("compensation_partial_shortfall", short_ev)
            self._push_notifications([short_ev])
            if events_out is not None:
                events_out.append(short_ev)
            return short_ev
        return None

    def _finalize_comp_with_existing_order(
        self, item: QueuedCompensationOrder, existing_ord: OrderRecord, now: str
    ) -> bool:
        """P1-1 (Round 6), Round 2 P1-D & Round 3 P1-1/P1-2:
        If orders already exist for `item.id`, NEVER requeue the whole item!
        - Counts EVERY order that reached the broker (including `cancelled`!) and excludes ONLY `rejected`.
        - For TW split compensations with a genuine shortfall (and no unknown leg), atomically creates
          at most one deterministic `f"{item.id}-rem"` remainder AND marks `item` executed in ONE `db.atomic()` block.
        Returns True when any linked order is in an ambiguous/unknown state (`pending_submit`, `unknown`, `needs_review`).
        """
        if item.status == "processing" and self.db.cancel_comp_if_marked(item):
            return False
        all_ords = self.db.find_orders_by_comp_id(item.id)
        if not all_ords:
            all_ords = [existing_ord]
        is_unknown_ord = any(o.status in ("pending_submit", "unknown", "needs_review") for o in all_ords)
        broker_reached_ords = [o for o in all_ords if spot_receipt.dispatched_quantity(o)]
        sent_qty = sum(spot_receipt.dispatched_quantity(o) for o in broker_reached_ords)
        # Round 4 P3-3: Compare against `planned_exec_qty` (check in-memory + DB copy so recovery never misses it!)
        eff_planned = item.planned_exec_qty
        if not (eff_planned and eff_planned > 0):
            try:
                db_item = self.db.get_compensation_order(item.id)
                if db_item is not None and db_item.planned_exec_qty and db_item.planned_exec_qty > 0:
                    eff_planned = db_item.planned_exec_qty
            except Exception:
                pass
        target_qty = int(eff_planned) if (eff_planned and eff_planned > 0) else int(item.quantity)
        ref = existing_ord.broker_order_id or existing_ord.id
        if is_unknown_ord:
            upd_unk = item.model_copy(
                update={
                    "status": "failed",
                    "planned_exec_qty": eff_planned if item.source == "custom_etf" else None,
                    "wait_code": "unknown_reconcile" if item.source == "custom_etf" else item.wait_code,
                    "resolution_note": f"已有對應委託 {ref} 狀態不明，已停止自動重送，請人工核對歷史委託與券商 App",
                    "resolved_at": now,
                }
            )
            try:
                with self.db.atomic():
                    self.db.save_compensation_order(upd_unk)
                    if item.source == "custom_etf" and item.etf_basket_id:
                        self._pause_remaining_etf_basket_comps(
                            item.etf_basket_id,
                            exclude_comp_id=item.id,
                            trigger_symbol=item.symbol,
                            now=now,
                        )
                item.status = upd_unk.status
                item.planned_exec_qty = upd_unk.planned_exec_qty
                item.wait_code = upd_unk.wait_code
                item.resolution_note = upd_unk.resolution_note
                item.resolved_at = upd_unk.resolved_at
                # Round 4 P3-1: Emit failure alert after commit!
                self._emit_compensation_failed(item)
            except Exception:
                logger.exception("Failed saving unknown finalized compensation item %s", item.id)
            return True

        if broker_reached_ords:
            item.planned_exec_qty = eff_planned
            base_note = (
                f"已偵測到對應委託共 {len(broker_reached_ords)} 筆（{sent_qty:,}/{target_qty:,} 股），免重複送單"
                if len(broker_reached_ords) > 1 or sent_qty < target_qty
                else f"已偵測到對應委託 {ref}（狀態：{existing_ord.status}），免重複送單"
            )
            rem_st: Literal["queued", "resting_limit"] = "queued"
            try:
                self._finalize_executed_comp_with_shortfall(
                    item,
                    target_qty,
                    sent_qty,
                    base_note,
                    now,
                    is_unknown=False,
                    rem_status=rem_st,
                    label_prefix="重啟恢復",
                )
            except Exception:
                logger.exception("Failed atomically finalizing compensation item %s", item.id)
            return False

        if item.source == "custom_etf" and item.wait_code != "unknown_reconcile":
            if self._requeue_after_broker_reject(item, now, existing_ord.note, item.action, existing_ord.reject_category):
                return False
        upd_rej = item.model_copy(
            update={
                "status": "failed",
                "planned_exec_qty": None,
                "resolution_note": f"已有對應委託 {ref}（終態：{existing_ord.status}），不再重複送單",
                "resolved_at": now,
            }
        )
        try:
            with self.db.atomic():
                self.db.save_compensation_order(upd_rej)
            item.status = upd_rej.status
            item.planned_exec_qty = None
            item.resolution_note = upd_rej.resolution_note
            item.resolved_at = upd_rej.resolved_at
            # Round 4 P3-1: Emit failure alert when broker rejected queued/resting order!
            self._emit_compensation_failed(item)
        except Exception:
            logger.exception("Failed saving rejected finalized compensation item %s", item.id)
        return False

    def _restore_or_finalize_comp_item(
        self,
        item: QueuedCompensationOrder,
        restore_status: str,
        restore_note: str,
        now: str,
    ) -> str:
        """P1-1 (Round 6 & 7): Only restore a compensation item to `queued`/`resting_limit` when ZERO
        corresponding order exists in DB; otherwise finalize it immediately to prevent duplicate sends!
        If DB lookup/save itself hits a transient error, leave as `processing` so the next tick's
        `_recover_stuck_processing_compensations()` repairs it safely once unlocked.
        Returns one of: `"restored"`, `"finalized"`, `"finalized_unknown"`, `"error"`.
        """
        try:
            existing_ord = self._find_existing_comp_order(item.id)
        except Exception:
            logger.exception(
                "Failed checking existing order for compensation %s; leaving processing for next-tick repair",
                item.id,
            )
            return "error"
        if existing_ord is not None and existing_ord.id not in self._unsent_rollback_queue:
            was_unknown = self._finalize_comp_with_existing_order(item, existing_ord, now)
            return "finalized_unknown" if was_unknown else "finalized"
        item.status = restore_status  # type: ignore[assignment]
        item.planned_exec_qty = None
        item.resolution_note = restore_note
        item.resolved_at = None
        try:
            with self.db.atomic():
                if self.db.cancel_comp_if_marked(item):
                    return "finalized"
                self.db.save_compensation_order(item)
                return "restored"
        except Exception:
            logger.exception("Failed restoring compensation item %s to %s", item.id, restore_status)
            return "error"

    def _requeue_comp_waiting(
        self,
        item: QueuedCompensationOrder,
        note: str,
        now: str,
        delay_sec: int,
        *,
        wait_code: Optional[str] = None,
    ) -> str:
        """Red-team P0-2 / P1-5 / P1-10: keep the intent (`queued`) and retry after `delay_sec` instead of `failed`.
        Only when nothing for this compensation reached the broker (otherwise it is finalized, never re-sent)."""
        outcome = self._restore_or_finalize_comp_item(item, "queued", note, now)
        if outcome == "restored":
            fresh = self.db.get_compensation_order(item.id)
            if fresh is not None and fresh.status == "queued":
                fresh.next_retry_at = (datetime.now(timezone.utc) + timedelta(seconds=int(delay_sec))).isoformat()
                fresh.retry_count = int(fresh.retry_count or 0) + 1
                if wait_code is not None:
                    fresh.wait_code = wait_code
                self.db.save_compensation_order(fresh)
                item.next_retry_at, item.wait_code, item.retry_count = fresh.next_retry_at, fresh.wait_code, fresh.retry_count
        return outcome

    def _requeue_comp_pre_submit(self, item: QueuedCompensationOrder, exc: BaseException, now: str) -> str:
        """An exception raised BEFORE any order reached the broker (quote not ready, temporarily untradable,
        disposition reservation failed, broker reconnecting...) never kills the user's intent."""
        if isinstance(exc, _DispositionReserveFailed):
            outcome = self._requeue_comp_waiting(
                item, f"{exc}（意圖保留，2 分鐘後自動重試）", now, 120, wait_code="disposition_reserve_failed"
            )
        elif isinstance(exc, ValueError):
            outcome = self._requeue_comp_waiting(item, f"尚未送出委託：{exc}（意圖保留，60 秒後自動重試）", now, 60)
        else:
            logger.exception("Unexpected pre-submit error on compensation %s", item.id)
            outcome = self._requeue_comp_waiting(
                item, f"尚未送出委託：執行異常 {exc}（意圖保留，5 分鐘後自動重試）", now, 300
            )
        if outcome == "restored":
            self._notify_comp_waiting_throttled(item, str(exc))
        return outcome

    def _notify_comp_waiting_throttled(self, item: QueuedCompensationOrder, why: str) -> Optional[dict[str, Any]]:
        """Red-team P2-7: a pre-submit blocker that never clears (e.g. the shares were sold in the broker app) must
        not spin silently for 30 days: push on the first occurrence, then at most once every 30 minutes per intent."""
        last_map: dict[str, float] = getattr(self, "_comp_wait_notify_last", None) or {}
        self._comp_wait_notify_last = last_map
        key = item.intent_id or item.id
        now_m = time.monotonic()
        last = last_map.get(key)
        if last is not None and now_m - last < 1800.0:
            return None
        last_map[key] = now_m
        act = "買進" if item.action == "BUY" else "賣出"
        ev = {
            "event": "compensation_waiting_retry",
            "symbol": item.symbol,
            "item": item.model_dump(),
            "reason": (
                f"{item.symbol} 排隊{act} {int(item.quantity):,} 股尚未送出（{why[:160]}），意圖保留並持續自動重試；"
                "若原因不會自行解除（例如券商端庫存已不足），請至 GridTrader 取消此排隊單"
            ),
        }
        self._emit("compensation_waiting_retry", ev)
        self._push_notifications([ev])
        return ev

    def _retry_owner_active(self, item, split):
        if item.id.startswith("comp-pprot-") or self.is_kill_switch_active():
            return False
        if item.source == "spot":
            position = self.db.get_manual_position(item.symbol)
            return item.action == "BUY" or bool(position and position.shares > 0)
        if item.source == "custom_etf":
            etf = self.db.get_custom_etf_checked(item.bot_id or "")
            return bool(etf and any(c.symbol == item.symbol for c in etf.constituents))
        bot = self.db.get_bot_checked(item.bot_id or "")
        if (not bot or bot.is_paused or bot.status == "paused" or bot.strategy_type == "classic_grid"
                or (bot.buy_paused and item.action == "BUY") or bot.custom_etf_id != item.custom_etf_id
                or (item.cycle_count is not None and item.cycle_count != bot.cycle_count)):
            return False
        if bot.custom_etf_id:
            basket = self._find_etf_basket(bot, item.leg_type, item.leg_index)
            if not basket or not item.etf_basket_id or basket.etf_basket_id != item.etf_basket_id:
                return False
            return any(leg.symbol == item.symbol and not leg.halt_reason
                       and not self._etf_leg_held(leg, self.get_market_session())
                       and leg.filled_shares < leg.planned_shares for leg in basket.etf_legs)
        if bot.symbol != item.symbol:
            return False
        if item.leg_type == "tranche":
            return any(t.index == item.leg_index and (t.status == "waiting" or (split and t.status == "submitted"))
                       for t in bot.tranches)
        if item.leg_type == "tp_tier":
            return any(t.tier == item.leg_index and (t.status in ("waiting", "armed") or (split and t.status == "submitted"))
                       for t in bot.tp_tiers)
        return True

    def _reconcile_executed_rejection(self, order):
        """Called in the rejection transaction. Never detach or reopen an executed parent."""
        if (not order.comp_id or not order.reject_category or order.filled_quantity or evidence.cancelling(order)
                or order.manually_filled or order.manual_fill_reversed or order.last_fractional_qty
                or order.tentative_fill_price or order.pricing_requires_deals
                or any(self.db.get_kv(k + order.id) for k in evidence.EVIDENCE_KEYS)):
            return None
        parent = self.db.get_compensation_order(order.comp_id)
        if (not parent or self.db.comp_cancelled(parent)
                or parent.status != "executed" or parent.symbol != order.symbol
                or parent.action != order.action or parent.bot_id != order.bot_id
                or (order.etf_basket_id and parent.etf_basket_id != order.etf_basket_id)
                or (parent.cycle_count is not None and order.cycle_count not in (None, parent.cycle_count))
                or (parent.source == "custom_etf" and not etf_execution.confirmed(self.db, parent, order))):
            return None
        linked = self.db.find_orders_by_comp_id(parent.id)
        split = len(linked) > 1 or parent.id.endswith(("-retry", "-rem"))
        cat = order.reject_category
        delay = etf_execution.retry_delay(parent, cat)
        qty = min(order.quantity, parent.quantity, parent.planned_exec_qty or parent.quantity)
        if not delay or any(o.user_cancel_requested for o in linked) or not self._retry_owner_active(parent, split):
            qty = 0
        if qty and parent.source == "spot" and parent.action == "SELL":
            held = self.db.get_manual_position(order.symbol).shares
            qty = min(qty, max(0, held - self._get_reserved_manual_sell_shares(order.symbol)))
        event = dict(action="confirmed_rejected", symbol=order.symbol, order_id=order.id)
        note = f"券商確認委託 {order.id} 未成交並拒單（{self._reject_label(cat)}）"
        if qty > 0:
            child_id = parent.id + "-retry"
            first = self.db.get_compensation_order(child_id)
            if first:
                child_id = f"{parent.id}-{order.id}-retry"
                if order.id in first.rolled_order_ids or self.db.get_compensation_order(child_id):
                    return None
            child = parent.model_copy(update=dict(
                id=child_id, intent_id=parent.intent_id or parent.id, quantity=qty,
                status="queued", created_at=utc_now_iso(), resolved_at=None, planned_exec_qty=None,
                cash_deferred=False, is_gap_fill=bool(parent.custom_etf_id or parent.is_gap_fill),
                rolled_order_ids=[*parent.rolled_order_ids, order.id], retry_count=parent.retry_count + 1,
                wait_code=etf_execution.retry_code(cat), next_retry_at=etf_execution.retry_at(self._now_utc(), delay),
                resolution_note=note + f"，保留原委託限制，稍後重試 {qty:,} 股。",
            ))
            if child.action == "BUY" and child.budget_cap_usd > 0 and (qty < parent.quantity or self.market == "TW"):
                child.budget_cap_usd = etf_execution.available_budget(self, parent, 0)
            self.db.save_compensation_order(child)
            event.update(action="requeued_after_reject", retry_comp_id=child_id)
            note += f"，已排入重試補償單 ({child_id})"
        else:
            note += "，已停止自動重試。"
        parent.resolution_note += "｜" + note
        self.db.save_compensation_order(parent)
        return dict(event, reason=note, item=parent.model_dump())

    def _requeue_after_broker_reject(
        self, item: QueuedCompensationOrder, now: str, message: str, side: str, category: str = ""
    ) -> bool:
        """Return True if handled, including a cancellation that must not be overwritten as failed."""
        with self.db.atomic():
            if self.db.cancel_comp_if_marked(item):
                return True
            linked = self.db.find_orders_by_comp_id(item.id)
            if not linked or side != item.action or any(
                o.status != "rejected" or o.filled_quantity or o.user_cancel_requested for o in linked
            ):
                return False
            cat = category or linked[-1].reject_category or classify_rejection(message or "")
            delay = etf_execution.retry_delay(item, cat)
            if (not delay or etf_execution.cooling_down(item, self._now_utc())
                    or self.is_kill_switch_active(self.db.get_settings())):
                return False
            item.retry_count += 1
            for o in linked:
                o.comp_id = None
                o.reject_category = o.reject_category or cat
                if o.idempotency_key:
                    o.idempotency_key = f"rej{item.retry_count}:{o.idempotency_key}"
                o.note = f"{o.note} | 補償意圖保留重試（{self._reject_label(cat)}）"
                self.db.save_order(o)
            item.status = "queued"
            item.next_retry_at = etf_execution.retry_at(self._now_utc(), delay)
            item.wait_code = etf_execution.retry_code(cat)
            item.planned_exec_qty = item.resolved_at = None
            item.resolution_note = (
                f"券商暫時拒單（{self._reject_label(cat)}：{(message or '')[:120]}），意圖保留，{delay} 秒後自動重試"
            )
            self.db.save_compensation_order(item)
        return True

    def _abort_rebalance_buys(self, item, now):
        """Terminate unsent buys, including retries, without cancelling live exchange orders."""
        if item.etf_trade_action != "REBALANCE" or not item.etf_basket_id:
            return
        with self.db.atomic():
            for sibling in self.db.list_compensation_orders_by_basket(item.etf_basket_id):
                if (sibling.bot_id != item.bot_id or sibling.source != "custom_etf" or sibling.action != "BUY"
                        or sibling.status not in ("queued", "resting_limit")
                        or self.db.find_orders_by_comp_id(sibling.id)):
                    continue
                prior = sibling.status
                sibling.status, sibling.wait_code = "cancelled_user", ""
                sibling.resolution_note = "再平衡賣單零成交終止，取消尚未送出的買單"
                sibling.resolved_at = now
                self.db.update_compensation_order_if_status(sibling, prior)

    def _reconcile_unknown_etf_comps(self) -> None:
        """A new proof is required before releasing a basket, including after a restart."""
        for item in self.db.list_compensation_orders(status="failed"):
            if item.source != "custom_etf" or item.wait_code != "unknown_reconcile":
                continue
            orders = self.db.find_orders_by_comp_id(item.id)
            if not orders or not all(etf_execution.confirmed(self.db, item, o) for o in orders):
                continue
            now = utc_now_iso()
            if item.etf_trade_action == "REBALANCE" and any(etf_execution.failed_sell(o) for o in orders):
                with self.db.atomic():
                    self._abort_rebalance_buys(item, now)
                    item.wait_code, item.planned_exec_qty = "", None
                    item.resolution_note = "已核對再平衡賣單零成交終止，未續送買單"
                    self.db.save_compensation_order(item)
                continue
            if any(o.status != "rejected" or o.filled_quantity for o in orders):
                self._finalize_comp_with_existing_order(item, orders[0], now)
                continue
            cat = orders[-1].reject_category or classify_rejection(orders[-1].note)
            delay = etf_execution.retry_delay(item, cat)
            with self.db.atomic():
                if (self.db.comp_cancelled(item) or not self._retry_owner_active(item, False)
                        or not all(etf_execution.retry_delay(item, o.reject_category or classify_rejection(o.note))
                                   for o in orders)):
                    delay = None
                if delay and not self.db.get_compensation_order(item.id + "-retry"):
                    retry = item.model_copy(update={
                        "intent_id": item.intent_id or item.id, "cash_deferred": False,
                        "rolled_order_ids": [*item.rolled_order_ids, *(o.id for o in orders)],
                        "quantity": min(item.quantity, item.planned_exec_qty or item.quantity),
                        "id": item.id + "-retry", "status": "queued", "created_at": now, "resolved_at": None,
                        "planned_exec_qty": None, "retry_count": item.retry_count + 1,
                        "wait_code": etf_execution.retry_code(cat),
                        "next_retry_at": etf_execution.retry_at(self._now_utc(), delay),
                        "resolution_note": f"已與券商 API 對帳確認前次委託暫時拒單（{self._reject_label(cat)}），{delay} 秒後自動重試",
                    })
                    self.db.save_compensation_order(retry)
                item.wait_code = ""
                item.planned_exec_qty = None
                item.resolution_note = (
                    f"已與券商 API 自動對帳確認委託遭暫時拒單（{self._reject_label(cat)}），已自動排入重試補償單 ({item.id}-retry)"
                    if delay else f"券商已確認拒單（{self._reject_label(cat)}）"
                )
                self.db.save_compensation_order(item)

    def _finish_etf_comp_problem(self, item, result, now, paused_baskets):
        unknown = result["event"] == "order_unknown"
        failed_sell = not unknown and item.action == "SELL" and item.etf_trade_action == "REBALANCE"
        reason = result.get("reason") or result.get("message") or (result.get("order") or {}).get("note", "")
        if not unknown and not failed_sell and self._requeue_after_broker_reject(item, now, reason, item.action):
            return
        item.status = "failed"
        item.resolved_at = now
        item.wait_code = "unknown_reconcile" if unknown else ""
        if not unknown:
            item.planned_exec_qty = None
        label = "狀態不明（已鎖定待對帳，不重送）" if unknown else "遭券商拒單"
        item.resolution_note = f"自組 ETF 開盤補償{label}：{reason}"
        with self.db.atomic():
            if failed_sell:
                self._abort_rebalance_buys(item, now)
            if unknown and item.etf_basket_id:
                paused_baskets.add(item.etf_basket_id)
                self._pause_remaining_etf_basket_comps(item.etf_basket_id, item.id, item.symbol, now)
            self.db.save_compensation_order(item)

    def _recover_stuck_processing_compensations(self) -> list[dict[str, Any]]:
        """P1-1 (Round 7): Repair ANY leftover `processing` compensation rows on startup AND at the start
        of every `process_compensation_queue` / `evaluate_resting_compensation_orders` call (under `_engine_lock`,
        BEFORE kill-switch, market-hours, or empty-queue early returns).
        Because all compensation execution holds `_engine_lock`, any `processing` row seen here is ALWAYS
        left over from an interrupted run or transient DB lock. Repairs DB state ONLY (never sends orders!).
        """
        try:
            stuck = self.db.list_compensation_orders(status="processing")
        except Exception:
            logger.exception("Failed listing stuck processing compensation rows")
            return []
        if not stuck:
            return []
        now = utc_now_iso()
        events: list[dict[str, Any]] = []
        for item in stuck:
            try:
                # Finalization owns its commit. Its error handler must run after
                # rollback, so a failed parent write cannot leave an orphan child.
                if not self.db.cancel_comp_if_marked(item):
                    outcome = self._restore_or_finalize_comp_item(
                        item, "queued", "自動修復：前次執行中斷且未送出委託，已重新排入開盤補償佇列", now)
                    if outcome == "error" or item.status == "processing":
                        continue
                events.append({"event": "compensation_recovered", "item": item.model_dump()})
            except Exception:
                logger.exception(
                    "Failed recovering stuck processing compensation %s; will retry next tick",
                    item.id,
                )
        return events

    def evaluate_resting_compensation_orders(self) -> list[dict[str, Any]]:
        """Wave 2 (A2-comp): the pure-software "resting limit" monitor (10 s polling that could miss a brief touch) was
        removed. Legacy `resting_limit` rows are migrated back to `queued` so the open processor places a REAL limit
        order at the locked price (floor / cap) every trading day until filled or cancelled in GridTrader."""
        with self._mutation_lock("evaluate_resting_compensation_orders"):
            self._flush_unsent_rollbacks()
            self._recover_stuck_processing_compensations()
            events: list[dict[str, Any]] = []
            for item in self.db.list_compensation_orders(status="resting_limit"):
                locked_px = float(item.resting_limit_price or item.original_trigger_price or 0.0)
                if item.action == "SELL" and locked_px > 0:
                    item.min_sell_floor_price = max(float(item.min_sell_floor_price or 0.0), locked_px)
                    item.original_trigger_price = locked_px
                elif item.action == "BUY" and locked_px > 0:
                    item.max_buy_limit_price = (
                        min(float(item.max_buy_limit_price), locked_px) if item.max_buy_limit_price else locked_px
                    )
                item.status = "queued"
                item.resting_limit_price = None
                item.rested_during_real_rth = False
                item.rested_et_date = None
                item.wait_code = "gap_wait"
                item.resolution_note = (
                    f"舊版軟體鎖價單已轉為{'模擬' if self._is_paper_broker() else '真實'}限價單，"
                    f"於每個交易日{'08:30 起以 ROD' if self.market == 'TW' else '開盤後'}掛在鎖定價位續等成交"
                )
                if self.db.update_compensation_order_if_status(item, "resting_limit"):
                    events.append({"event": "compensation_migrated", "item": item.model_dump()})
            return events

    def _comp_account_matches(self, item):
        if item is None:
            return False
        accounts = self.db.comp_accounts(item)
        mode = self.broker.broker_type
        if self.db.active_mode in LIVE_ACCOUNT_IDS and mode != self.db.active_mode:
            return False
        if mode not in LIVE_ACCOUNT_IDS:
            return not accounts or (self.db.active_mode == mode and mode in SHIOAJI_SIM_ACCOUNT_IDS
                                    and accounts == {evidence.account_digest(self._session_order_identity())})
        identity = self._session_order_identity()
        digest = evidence.account_digest(identity)
        return (bool(digest) and accounts == {digest}
                and self.db.verify_live_account(mode, digest, allow_pin=False))

    def _quarantine_foreign_comp(self, item, events):
        marker = "comp_account_hold:" + item.id
        if self._comp_account_matches(item):
            if item.wait_code == "account_mismatch":
                with self.db.atomic():
                    saved = self.db.get_kv(marker)
                    if not saved:
                        return True
                    item.wait_code, item.resolution_note = json.loads(saved)
                    if not self.db.update_compensation_order_if_status(item, "queued"):
                        return True
                    self.db.delete_kv(marker)
            return False
        # Keep the reservation visible and counted, including in ETF gap calculations.
        if item.wait_code != "account_mismatch":
            saved = json.dumps([item.wait_code, item.resolution_note], ensure_ascii=False)
            item.wait_code = "account_mismatch"
            item.resolution_note = "補償單帳戶歸屬未確認，已隔離保留圈存，請核對原交易帳戶。"
            with self.db.atomic():
                if not self.db.update_compensation_order_if_status(item, "queued"):
                    return True
                self.db.set_kv(marker, saved)
            event = dict(event="compensation_failed", reason=item.resolution_note, item=item.model_dump())
            self._emit("compensation_failed", event)
            events.append(event)
        return True

    def _split_sibling(self, item, order):
        if not order.comp_id:
            return False
        return (order.comp_id in self.db.comp_lineage(item)
                or bool(self.db.comp_lineage(item) & set(self.db.comp_ancestors(order.comp_id)))
                or bool(item.intent_id and (parent := self.db.get_compensation_order(order.comp_id))
                        and parent.intent_id == item.intent_id))

    def process_compensation_queue(
        self, force_simulate_open: bool = False
    ) -> list[dict[str, Any]]:
        """Reconcile interrupted attempts before submitting eligible queued orders in market order."""
        with self._mutation_lock("process_compensation_queue"):
            # P1-1 (Round 7) & P2-2 (Round 8): Repair unsent rollbacks & stuck `processing` items BEFORE early returns!
            self._flush_unsent_rollbacks()
            self._recover_stuck_processing_compensations()
            settings = self.db.get_settings()
            if self.is_kill_switch_active(settings):
                return []
            self._reconcile_unknown_etf_comps()
            self._resume_pending_baskets()
            session = self.get_market_session()
            # Wave 2 (A1/A11): a reservation whose trading date passed (gap rest, cash shortfall, T+0 lock, band,
            # outage, closure) is NEVER dropped: it rolls to the next real trading day. Manual intents count real
            # trading days and only expire after 30 of them (with a notification).
            exp_events: list[dict[str, Any]] = []
            isolated = set()
            for q_item in self.db.list_compensation_orders(status="queued"):
                if self.db.cancel_comp_if_marked(q_item):
                    continue
                if not q_item.custom_etf_id and self._reservation_target_closed(q_item.target_et_date):
                    self._roll_forward_queued_reservations(date.fromisoformat(str(q_item.target_et_date)))
                    q_item = self.db.get_compensation_order(q_item.id)
                    if not q_item or q_item.status != "queued":
                        continue
                if self._quarantine_foreign_comp(q_item, exp_events):
                    isolated.add(q_item.id)
                    continue
                if q_item.custom_etf_id:
                    continue  # Custom ETF bot baskets refill across days on their own (A8)
                roll_ev = self._roll_comp_forward(q_item, session)
                if roll_ev:
                    exp_events.append(roll_ev)
            if exp_events:
                self._push_notifications(exp_events)
            if force_simulate_open or not self._must_queue_for_rth(session):
                etf_items = [c for c in self.db.list_compensation_orders(status="queued")
                             if c.custom_etf_id and c.id not in isolated]
                exp_events.extend(self._process_etf_bot_compensations(etf_items, settings, force=force_simulate_open))
            if not force_simulate_open and not session.can_execute_rth_now and not (
                self.market == "TW" and getattr(session, "is_preopen_auction", False)
            ):
                return exp_events
            # P1-4: Check queue FIRST so empty queue NEVER fires offline health alerts every 10s!
            queued = [c for c in self.db.list_compensation_orders(status="queued")
                      if not c.custom_etf_id and c.id not in isolated]
            if not queued:
                return exp_events
            # P1-2: Never claim or drop queued compensations while broker is disconnected/degraded!
            unhealthy_ev = self._check_broker_healthy_for_order()
            if unhealthy_ev is not None:
                if unhealthy_ev.get("event") == "broker_unhealthy_alert":
                    exp_events.append(unhealthy_ev)
                return exp_events

            # R2 P2-B: Process strictly in FIFO queue order (`created_at, id`), ignoring later queued BUY
            # reservations when evaluating an earlier item so deferred items NEVER mutually deadlock each other!
            queued.sort(key=lambda c: (c.created_at or "", c.id))
            results: list[dict[str, Any]] = list(exp_events)
            paused_etf_baskets: set[str] = set()

            for q_idx, item in enumerate(queued):
                if (
                    item.source == "custom_etf"
                    and item.etf_basket_id
                    and item.etf_basket_id in paused_etf_baskets
                ):
                    continue
                check_mutation_cancelled("process_compensation_queue_item")
                # R2 P3-1: Re-read the live DB row before any pre-check so aborted/finalized legs
                # from earlier iterations (including exception paths) are NEVER resurrected!
                try:
                    live_item = self.db.get_compensation_order(item.id)
                except Exception:
                    logger.exception("Skipping unreadable queued compensation item %s", item.id)
                    continue
                if live_item is None or live_item.status != "queued":
                    continue
                item = live_item
                if item.source == "spot" and item.wait_code == "t1_locked" and item.target_et_date:
                    if (session.et_date_str < item.target_et_date or
                            session.tw_time_str[:5] < spot_receipt.tw_comp_open_time(item)):
                        continue
                elif not session.can_execute_rth_now and not force_simulate_open:
                    continue
                later_queued_buy_ids = {
                    q.id
                    for q in queued[q_idx + 1 :]
                    if q.action == "BUY"
                    and not (
                        q.source == "custom_etf"
                        and q.etf_basket_id
                        and q.etf_basket_id in paused_etf_baskets
                    )
                }
                fifo_exclude_ids = {item.id} | later_queued_buy_ids
                now = utc_now_iso()
                existing_comp_ord = self._find_existing_comp_order(item.id)
                if existing_comp_ord is not None:
                    was_unknown = self._finalize_comp_with_existing_order(item, existing_comp_ord, now)
                    if was_unknown and item.source == "custom_etf" and item.etf_basket_id:
                        paused_etf_baskets.add(item.etf_basket_id)
                    continue
                # P1-2: Never fire compensation orders for paused bots!
                # Defer (keep queued!) when paused ONLY for recoverable auto_reject_cooldown!
                if item.source == "bot":
                    bot_chk = self.db.get_bot(item.bot_id or "")
                    if bot_chk and (bot_chk.is_paused or bot_chk.status == "paused"):
                        if bot_chk.pause_reason == "auto_reject_cooldown":
                            if item.action != "SELL":
                                continue  # Wave 1 (4): cooldown suspends buys only; protective SELLs proceed
                        else:
                            item.status = "cancelled_user"
                            item.resolution_note = "機器人已暫停，取消開盤補償送單"
                            item.resolved_at = now
                            self.db.update_compensation_order_if_status(item, "queued")
                            continue
                    if bot_chk and bot_chk.buy_paused and item.action == "BUY":
                        item.status = "cancelled_user"
                        item.resolution_note = "機器人已停止加碼（只賣不買），取消開盤買進補償"
                        item.resolved_at = now
                        self.db.update_compensation_order_if_status(item, "queued")
                        continue
                    if bot_chk and item.action == "BUY" and self._bot_exit_active(bot_chk):
                        continue  # red-team P1-1: no buy while Tier 3 is liquidating; kept for a possible revert
                elif item.source == "custom_etf":
                    try:
                        etf_chk = self.db.get_custom_etf_checked(item.bot_id or "")
                    except CorruptRowError as cre:
                        self._report_corrupt_custom_etfs(
                            [{"etf_id": cre.row_id, "ticker": cre.label, "error": str(cre.cause)}]
                        )
                        continue
                    if not etf_chk:
                        item.status = "failed"
                        item.resolution_note = "自組 ETF 已不存在，終止開盤補償送單"
                        item.resolved_at = now
                        self.db.update_compensation_order_if_status(item, "queued")
                        continue
                    if not any(c.symbol == item.symbol.upper().strip() for c in etf_chk.constituents):
                        item.status = "cancelled_user"
                        item.resolution_note = f"成分股 {item.symbol} 已自自組 ETF 移除，取消開盤補償送單"
                        item.resolved_at = now
                        self.db.update_compensation_order_if_status(item, "queued")
                        continue
                    if item.etf_trade_action == "REBALANCE" and item.action == "BUY" and item.etf_basket_id:
                        sells = [c for c in self.db.list_compensation_orders_by_basket(item.etf_basket_id)
                                 if c.bot_id == item.bot_id and c.source == "custom_etf" and c.action == "SELL"]
                        if any(c.status == "cancelled_user" or (c.status == "failed" and c.wait_code != "unknown_reconcile")
                               or any(etf_execution.failed_sell(o) for o in self.db.find_orders_by_comp_id(c.id))
                               for c in sells):
                            self._abort_rebalance_buys(item, now)
                            continue
                        if any(c.status in ("queued", "processing", "resting_limit") for c in sells):
                            continue
                    if item.etf_basket_id and self._has_etf_basket_unclear_order(
                        etf_chk.id, item.etf_basket_id, exclude_comp_id=item.id
                    ):
                        paused_etf_baskets.add(item.etf_basket_id)
                        continue
                    if item.action == "BUY" and any(
                        o.status in ("pending_submit", "unknown", "needs_review")
                        for o in self._get_etf_reserved_orders(etf_chk.id)
                    ):
                        item.rested_et_date = item.rested_et_date or session.et_date_str
                        item.rested_during_real_rth = bool(
                            item.rested_during_real_rth or session.can_execute_rth_now
                        )
                        item.resolution_note = "自組 ETF 尚有狀態不明或待核對委託，暫緩開盤買進補償待結案"
                        self.db.update_compensation_order_if_status(item, "queued")
                        continue

                # Wave 2: never fire a reservation meant for a LATER trading day (e.g. T+1-locked sells, rolled intents)
                if (
                    not force_simulate_open
                    and item.target_et_date
                    and session.et_date_str
                    and item.target_et_date > session.et_date_str
                ):
                    continue
                if item.next_retry_at and (not force_simulate_open or item.wait_code in ("band_wait", "reject_wait")):
                    try:
                        nra = datetime.fromisoformat(item.next_retry_at)
                        if (nra if nra.tzinfo else nra.replace(tzinfo=timezone.utc)) > self._now_utc():
                            continue
                    except ValueError:
                        pass
                preopen = bool(self.market == "TW" and getattr(session, "is_preopen_auction", False))
                is_manual_intent = bool(item.source == "spot" or item.leg_type == "manual_bot")
                user_limit = item.max_buy_limit_price if item.action == "BUY" else item.min_sell_floor_price
                immediate = item.tif in ("IOC", "FOK")
                if preopen and (immediate or (is_manual_intent and not force_simulate_open
                                              and (item.order_type == "MKT" or not user_limit))):
                    # Red-team P1-9: a market intent (or one-tap sell-all) without a user limit waits for 09:00's
                    # first REAL trade instead of resting at yesterday's close (a gap would strand it for days).
                    if item.wait_code != "preopen_wait":
                        item.wait_code = "preopen_wait"
                        item.resolution_note = (
                            f"台股盤前不支援 {item.tif}，預計於今日 09:00 起送出整張限價單。"
                            if immediate else "台股盤前（08:30–09:00）尚無真實成交價：市價意圖延至 09:00 首筆真實成交後以保護限價送出"
                        )
                        self.db.update_compensation_order_if_status(item, "queued")
                    continue
                # 2026/12/07 TWSE odd-lot reform: intraday odd-lot orders are accepted from 08:30 like whole lots
                # (first match 09:00) -> pure-odd / mixed queued intents go out together at 08:30, no `-odd` split.
                try:
                    quote = self.broker.get_quote(item.symbol)
                except MutationCancelledError:
                    raise
                except Exception:
                    logger.warning("Quote fetch failed for queued compensation %s (%s); will retry next tick", item.id, item.symbol)
                    continue
                if preopen:
                    # B7: 08:30 pre-open auction has no real print yet -> price from today's contract reference
                    try:
                        ref_px = float(self.broker.get_reference_price(item.symbol) or 0.0)
                    except Exception:
                        ref_px = 0.0
                    if ref_px <= 0 and not self._is_paper_broker():
                        continue
                    open_price = ref_px or float(quote.prev_close or quote.price or 0.0)
                    if open_price <= 0 or quote.is_halted:
                        continue
                else:
                    if not self._is_quote_tradable(quote, require_rth_ready=True):
                        continue
                    open_price = quote.price

                is_trailing_stop = bool(
                    item.is_trailing_stop
                    or (item.source == "bot" and item.action == "SELL" and item.leg_type == "tp_tier" and item.leg_index == 3)
                )

                # Wave 2 (A4): disposition stock needing prepayment -> buys wait (intent kept, never reserve_earmarking)
                if item.action == "BUY" and self._disposition_blocks_buy(item.symbol, int(item.quantity)):
                    if item.wait_code != "disposition_buy_hold":
                        item.wait_code = "disposition_buy_hold"
                        item.resolution_note = f"{item.symbol} 為需預收款之處置股，暫停買進（意圖保留，解除處置後自動恢復）"
                        self.db.update_compensation_order_if_status(item, "queued")
                        if item.bot_id:
                            bot_h = self.db.get_bot(item.bot_id)
                            if bot_h is not None and not bot_h.custom_etf_id:
                                hold_ev = self._sync_bot_disposition_hold(bot_h, True)
                                if hold_ev:
                                    results.append(hold_ev)
                    continue
                # Wave 2 (A3): TW T+0 lock — a manual / one-tap sell of shares bought today waits for the next 08:30
                if item.action == "SELL" and self.market == "TW" and item.source in ("spot", "bot") and not item.custom_etf_id:
                    if item.source == "spot":
                        pos_t1 = self.db.get_manual_position(item.symbol)
                        today_res, future_res = self._manual_sell_reservations(item.symbol, item.id)
                        locked = self._t0_locked(manual=True, symbol=item.symbol)
                        free_t1 = max((pos_t1.shares if pos_t1 else 0) - today_res - max(locked, future_res), 0)
                        free_t1 = self._t1_cap(free_t1, item.symbol)
                    else:
                        bot_t1 = self.db.get_bot(item.bot_id or "")
                        free_t1 = self._get_free_bot_sell_shares(bot_t1, exclude_comp_id=item.id) if bot_t1 else 0
                    if free_t1 <= 0 and (item.source == "spot" or (item.bot_id and self.db.get_bot(item.bot_id or "") and self.db.get_bot(item.bot_id or "").total_shares > 0)):
                        if item.wait_code != "t1_locked":
                            item.wait_code = "t1_locked"
                            item.resolution_note = "台股當日買進股數 T+0 不可賣，已保留賣出意圖，次一交易日 08:30 自動出場"
                            self.db.update_compensation_order_if_status(item, "queued")
                        continue
                    if item.source == "spot" and free_t1 < int(item.quantity):
                        item.planned_exec_qty = free_t1

                if not self.db.claim_compensation_order(item.id, "queued"):
                    continue
                item.status = "processing"

                if item.source == "custom_etf":
                    item.wait_code = ""
                    item.cash_deferred = False
                    item.next_retry_at = None
                if item.action == "BUY":
                    try:
                        gap_pct = (
                            round(
                                ((open_price - item.original_trigger_price) / item.original_trigger_price)
                                * 100.0,
                                2,
                            )
                            if item.original_trigger_price > 0
                            else 0.0
                        )
                        is_best_open_buy = bool(item.source == "spot" and item.cap_mode == "best_open")
                        is_manual_lmt_buy = (
                            item.source == "spot"
                            and item.order_type == "LMT"
                            and bool(item.max_buy_limit_price)
                        )
                        preopen_user_lmt = False
                        cap_lbl = ""
                        if is_best_open_buy:
                            # Off-hours manual MKT BUY: aim directly at the best live opening price (L1 ask1 / NBBO)
                            # with tight protective limit + automatic best-price reprice (never stranded below market!)
                            new_lmt = self._best_open_marketable_price(
                                item.symbol, "BUY", int(item.quantity), open_price, attempt=0, anchor_price=open_price
                            )
                            resting_at_cap = False
                        else:
                            # Wave 2 (A1): a gap above the cap NEVER cancels the intent — the order rests AT the cap.
                            new_lmt = self._round_market_price(
                                open_price * (1.0 + item.slippage_limit_pct / 100.0),
                                item.symbol,
                                "up",
                                clamp_action="BUY",
                            )
                            if item.cap_mode == "ref_plus_pct" or (item.order_type == "MKT" and not item.max_buy_limit_price):
                                try:
                                    ref_day = float(self.broker.get_reference_price(item.symbol) or 0.0)
                                except Exception:
                                    ref_day = 0.0
                                ref_day = ref_day or float(quote.prev_close or 0.0) or float(item.original_trigger_price or 0.0)
                                buy_cap = ref_day * (1.0 + item.max_chase_pct / 100.0)
                                cap_lbl = f"{'參考價' if self.market == 'TW' else '前收盤價'} +{item.max_chase_pct:g}% 當日上限"
                            elif item.max_buy_limit_price:
                                buy_cap = float(item.max_buy_limit_price)
                                cap_lbl = "指定限價上限" if is_manual_lmt_buy else "原目標價上限"
                            else:
                                buy_cap = float(item.original_trigger_price) * (1.0 + item.max_chase_pct / 100.0)
                                cap_lbl = f"原觸發價 +{item.max_chase_pct:g}% 上限"
                            cap_px = self._round_market_price(buy_cap, item.symbol, "down", clamp_limits=False)
                            resting_at_cap = new_lmt > cap_px + 1e-9
                            new_lmt = min(new_lmt, cap_px)
                            preopen_user_lmt = bool(
                                preopen and is_manual_intent and item.order_type == "LMT"
                                and item.max_buy_limit_price and item.cap_mode != "ref_plus_pct"
                            )
                            if preopen_user_lmt:
                                # Red-team P1-9: 08:30 call auction — the user's own limit (clamped to limit-up) goes in
                                # as is; never shrunk to "reference + slippage" (a gap-up would leave it unfilled all day)
                                new_lmt = cap_px
                                _ld_u, lu_u = self._get_tw_price_limits(item.symbol)
                                if lu_u and lu_u > 0 and new_lmt > lu_u + 1e-9:
                                    new_lmt = self._round_market_price(float(lu_u), item.symbol, "down", clamp_limits=False)
                        if self.market == "TW":
                            ld_b, _lu_b = self._get_tw_price_limits(item.symbol)
                            if ld_b and ld_b > 0 and new_lmt < ld_b - 1e-9:
                                # The cap is below today's limit-down: cannot fill today -> wait (rolled to next day)
                                self._restore_or_finalize_comp_item(
                                    item, "queued",
                                    f"{'今日參考價' if preopen else '開盤價'} {self._cur()}{open_price:,.2f}｜買進上限 {self._cur()}{new_lmt:,.2f} 低於今日跌停 {self._cur()}{ld_b:,.2f}，跨日排隊待價位進入漲跌停範圍",
                                    now,
                                )
                                fresh_bw = self.db.get_compensation_order(item.id)
                                if fresh_bw is not None and fresh_bw.status == "queued":
                                    fresh_bw.wait_code = "band_wait"
                                    self.db.save_compensation_order(fresh_bw)
                                continue
                        qty = item.quantity
                        eff_comp_tif: TifType = self._normalize_tif_for_market(item.tif)
                        tif_trim_note = ""
                        if self.market == "TW" and item.id.endswith(("-rem", "-retry")) and (item.budget_cap_usd > 0 or item.basket_budget_usd is not None):
                            qty = etf_execution.affordable(self, item, new_lmt, 0)
                        elif is_best_open_buy:
                            # Anti-default cash safety: if opening price rose above free cash, safely trim qty to affordable
                            # shares without ever overdrafting or bypassing unverifiable/mismatch balance guards!
                            _, _, open_buy_gross_bo = self._get_buy_reservations(
                                exclude_comp_id=item.id, exclude_comp_ids=fifo_exclude_ids, read_only=True
                            )
                            est_bo = self._calc_fees(
                                "BUY", qty, new_lmt, extra_monthly_vol_usd=open_buy_gross_bo, symbol=item.symbol, order_type="LMT", tif=eff_comp_tif
                            )
                            gate_bo = self._evaluate_buy_cash_gate(
                                est_bo.buy_cash_reserve_net,
                                candidate_gross_usd=est_bo.gross_order_value_usd,
                                exclude_comp_id=item.id,
                                exclude_comp_ids=fifo_exclude_ids,
                                symbol=item.symbol,
                                notify_on_block=False,
                                read_only=True,
                            )
                            if not gate_bo["allowed"] and str(gate_bo.get("block_code") or "") == "insufficient_cash":
                                eff_free_bo = float(gate_bo.get("effective_free_cash_usd") or 0.0)
                                buf_bo = max(float(gate_bo.get("buy_cash_buffer_pct") or 0.0), 0.0)
                                max_aff = self._calc_max_buyable_shares(
                                    unit_price=new_lmt,
                                    eff_free_cash=eff_free_bo,
                                    buf_pct=buf_bo,
                                    other_open_buy_gross=open_buy_gross_bo,
                                    symbol=item.symbol,
                                    tif=eff_comp_tif,
                                )
                                if 0 < max_aff < qty:
                                    tif_trim_note += f"（開盤價走高，依實際可用現金自動調整為 {max_aff:,}/{qty:,} 股）"
                                    qty = max_aff
                        elif item.source == "custom_etf" and (item.budget_cap_usd > 0 or item.basket_budget_usd is not None):
                            other = 0 if self.market == "TW" else self._get_buy_reservations(
                                exclude_comp_id=item.id, exclude_comp_ids=fifo_exclude_ids
                            )[2]
                            qty = etf_execution.affordable(self, item, new_lmt, other)
                        elif item.budget_cap_usd > 0 and open_price > item.original_trigger_price and not is_manual_lmt_buy:
                            if self.market == "TW" and eff_comp_tif in ("IOC", "FOK"):
                                max_q = self._calc_max_buyable_shares(
                                    new_lmt, item.budget_cap_usd, symbol=item.symbol, tif=eff_comp_tif)
                            else:
                                fee_rate = self._effective_buy_fee_rate(settings)
                                max_q = int(item.budget_cap_usd // max(new_lmt * (1.0 + fee_rate), 0.01))
                            qty = min(qty, max_q)
                        if self.market == "TW" and eff_comp_tif in ("IOC", "FOK") and qty % 1000:
                            item.status = "failed"
                            item.resolution_note = "預算重算後為零股，無法執行 IOC／FOK。未送單，請改選 ROD 或盤中整股。"
                            item.resolved_at = now
                            self.db.save_compensation_order(item)
                            self._emit_compensation_failed(item, results)
                            continue
                        if qty <= 0:
                            item.status = "failed"
                            item.resolution_note = "開盤重算後預算不足 1 股，已終止補償"
                            if item.source == "custom_etf":
                                item.resolution_note = f"開盤重算含{'' if self.market == 'TW' else '階梯'}手續費後預算不足 1 股，已終止補償"
                            item.resolved_at = now
                            self.db.save_compensation_order(item)
                            self._emit_compensation_failed(item, results)
                            continue

                        gap_desc = (
                            f"開盤市價最佳承接（開盤 {self._cur()}{open_price:,.2f}，保護限價 {self._cur()}{new_lmt:,.2f}，未成交自動追價）"
                            if is_best_open_buy
                            else (
                                f"{'今日參考價' if preopen else '開盤價'} {self._cur()}{open_price:.2f} 高於{cap_lbl}，嚴守上限 {self._cur()}{new_lmt:.2f} 掛{'' if self._is_paper_broker() else '真實'}限價單等回落"
                                f"（不取消，未成交每個交易日續掛）"
                                if resting_at_cap
                                else (
                                    f"台股盤前以指定限價 {self._cur()}{new_lmt:.2f} 直接掛出參與 09:00 開盤集合競價（成交價不高於限價）"
                                    if preopen_user_lmt
                                    else f"{'今日參考價低於原觸發' if preopen else '開盤跳空折價'} {abs(gap_pct):.2f}% 改以更甜價 {self._cur()}{new_lmt:.2f} 承接"
                                    if gap_pct < 0
                                    else f"開盤補償重定價 {self._cur()}{new_lmt:.2f}（變動 +{gap_pct:.2f}%）"
                                )
                            )
                        ) + tif_trim_note

                        if self.db.cancel_comp_if_marked(item):
                            continue
                        if item.source == "spot":
                            # Round 3 P1-2 & Round 4 P3-2/P3-3: Record trimmed qty in `planned_exec_qty` (NEVER overwrite `item.quantity`,
                            # and keep `item.status == "processing"`!) so crash recovery knows exact planned qty while postponement recovers full qty!
                            if qty != item.quantity:
                                item.status = "processing"
                                item.planned_exec_qty = qty
                                self.db.save_compensation_order(item)
                            res = self.place_spot_order(
                                SpotOrderRequest(
                                    symbol=item.symbol,
                                    action="BUY",
                                    order_type="LMT",
                                    tif=eff_comp_tif,
                                    quantity=qty,
                                    limit_price=new_lmt,
                                    note=f"開盤補償｜{gap_desc}" + (f"｜{item.note}" if item.note else ""),
                                ),
                                bypass_rth_queue=True,
                                comp_id=item.id,
                                exclude_comp_ids=fifo_exclude_ids,
                                idempotency_key=f"comp:{item.id}",
                                mkt_reprice_anchor_price=open_price if is_best_open_buy else None,
                                orig_order_type=item.order_type,
                                reprice_attempts=0,
                            )
                            is_unk_sb = isinstance(res, dict) and bool(res.get("unknown"))
                            if is_unk_sb:
                                item.status = "failed"
                                item.cash_deferred = False
                                item.resolution_note = (
                                    f"開盤買進補償狀態不明（已鎖定待對帳，不重送）：{res.get('message') or ''}"
                                )
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                self._emit_compensation_failed(item, results)
                            else:
                                sent_q_spot = int(res.get("sent_quantity", qty) if isinstance(res, dict) else qty)
                                self._finalize_executed_comp_with_shortfall(
                                    item,
                                    qty,
                                    sent_q_spot,
                                    gap_desc,
                                    now,
                                    results,
                                    is_unknown=False,
                                    rem_status="queued",
                                    clear_cash_deferred=True,
                                )
                            results.append({"event": "compensation_executed", "item": item.model_dump(), "result": res})
                        elif item.source == "custom_etf":
                            if qty != item.quantity:
                                item.status = "processing"
                                item.planned_exec_qty = qty
                                self.db.save_compensation_order(item)
                            res = self._execute_custom_etf_comp_leg(
                                item,
                                qty,
                                new_lmt,
                                f"開盤補償｜{gap_desc}",
                                exclude_comp_ids=fifo_exclude_ids,
                            )
                            ev_k = res.get("event")
                            if ev_k == "cancelled_user":
                                continue
                            if ev_k in ("broker_unhealthy_alert", "broker_unhealthy_suppressed"):
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "券商暫時離線，保留於開盤補償佇列待重試", now
                                )
                                continue
                            if ev_k == "blocked_kill_switch":
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "緊急急停攔截，保留於開盤補償佇列待解除急停後處理", now
                                )
                                continue
                            if ev_k == "buy_blocked_insufficient_cash":
                                if res.get("block_code") == "insufficient_cash":
                                    item.cash_deferred = True
                                item.rested_et_date = item.rested_et_date or session.et_date_str
                                item.rested_during_real_rth = bool(
                                    item.rested_during_real_rth or session.can_execute_rth_now
                                )
                                self._restore_or_finalize_comp_item(
                                    item,
                                    "queued",
                                    str(res.get("reason") or "防違約安全閘門攔截，保留於佇列待自動恢復"),
                                    now,
                                )
                                continue
                            if ev_k in ("etf_missing", "constituent_missing", "invalid_qty"):
                                item.status = "cancelled_user" if ev_k == "constituent_missing" else "failed"
                                item.resolution_note = str(res.get("reason") or "自組 ETF 開盤買進補償已終止")
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            if ev_k in ("order_rejected", "order_unknown"):
                                self._finish_etf_comp_problem(item, res, now, paused_etf_baskets)
                                continue
                            # P1-7 & Round 3 P1-1: Atomically finalize executed item + deterministic remainder!
                            sent_q_etf_b = int(res.get("sent_quantity", qty) if isinstance(res, dict) else qty)
                            self._finalize_executed_comp_with_shortfall(
                                item,
                                qty,
                                sent_q_etf_b,
                                gap_desc,
                                now,
                                results,
                                is_unknown=False,
                                rem_status="queued",
                                label_prefix="自組ETF",
                                clear_cash_deferred=True,
                            )
                            results.append({"event": "compensation_executed", "item": item.model_dump(), "result": res})
                        else:
                            bot = self.db.get_bot(item.bot_id or "")
                            if not bot:
                                item.status = "failed"
                                item.resolution_note = "機器人已不存在"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            if bot.is_paused or bot.status == "paused":
                                if bot.pause_reason == "auto_reject_cooldown":
                                    self._restore_or_finalize_comp_item(
                                        item, "queued", "機器人拒單冷卻中，保留開盤買進補償待自動恢復", now
                                    )
                                    continue
                                item.status = "cancelled_user"
                                item.resolution_note = "機器人已暫停，取消開盤買進補償"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            if item.cycle_count is not None and item.cycle_count != bot.cycle_count:
                                item.status = "cancelled_user"
                                item.resolution_note = f"屬於舊輪次（第 {item.cycle_count} 輪 != 第 {bot.cycle_count} 輪），取消開盤買進補償"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            # A split remainder can coexist only with proven working siblings
                            # from its own dispatch. Subtract every live share before sending it.
                            tr = next((t for t in bot.tranches if t.index == item.leg_index), None)
                            if item.leg_type == "manual_bot":
                                tr = None
                            siblings = self._open_buy_orders_for_tranche(bot.id, tr.index, bot.cycle_count) if tr else []
                            split_retry = (self.market == "TW" and item.id.endswith(("-rem", "-retry")) and bool(siblings) and all(
                                self._split_sibling(item, o) and o.symbol == item.symbol
                                and o.status in ("submitted", "partially_filled") and not o.user_cancel_requested
                                for o in siblings))
                            if item.leg_type != "manual_bot" and (tr is None or (
                                    tr.status != "waiting" and not (split_retry and tr.status == "submitted"))):
                                item.status = "cancelled_user"
                                item.resolution_note = (
                                    f"對應第 {item.leg_index} 批已處於 {tr.status if tr else '無效'} 狀態，略過重複買進"
                                )
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            if tr is not None:
                                qty = min(qty, self._remaining_tranche_shares(bot, tr))
                            if (siblings and not split_retry) or qty <= 0:
                                item.status = "cancelled_user"
                                item.resolution_note = f"第 {item.leg_index} 批已有在途委託或已買滿，略過重複買進"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            _, _, other_open_buy_gross = self._get_buy_reservations(
                                exclude_comp_id=item.id,
                                exclude_comp_ids=fifo_exclude_ids,
                            )
                            fees_chk = self._calc_fees(
                                "BUY", qty, new_lmt, extra_monthly_vol_usd=other_open_buy_gross
                            )
                            comp_gate = self._evaluate_buy_cash_gate(
                                fees_chk.buy_cash_reserve_net,
                                candidate_gross_usd=fees_chk.gross_order_value_usd,
                                exclude_comp_id=item.id,
                                exclude_comp_ids=fifo_exclude_ids,
                                symbol=item.symbol,
                                notify_on_block=True,
                                respect_fail_cache=True,
                            )
                            if not comp_gate["allowed"]:
                                # P2-3 / R3 P2-3: Requeue ALL anti-default cash/balance/mismatch blocks during RTH for
                                # safe self-recovery; release reservation when `insufficient_cash` so unaffordable
                                # deferred items NEVER starve affordable comps, bots, spot or ETF BUYs!
                                if comp_gate.get("block_code") == "insufficient_cash":
                                    item.cash_deferred = True
                                item.rested_et_date = item.rested_et_date or session.et_date_str
                                item.rested_during_real_rth = bool(
                                    item.rested_during_real_rth or session.can_execute_rth_now
                                )
                                defer_msg = str(
                                    comp_gate.get("reason")
                                    or "防違約安全閘門攔截，保留於開盤補償佇列待自動恢復"
                                )
                                self._restore_or_finalize_comp_item(item, "queued", defer_msg, now)
                                continue

                            if qty != item.quantity:
                                item.status = "processing"
                                item.planned_exec_qty = qty
                                self.db.save_compensation_order(item)
                            res = self._execute_buy_all_legs(
                                bot,
                                tr,
                                qty,
                                new_lmt,
                                f"開盤補償｜{gap_desc}",
                                comp_id=item.id,
                                exclude_comp_ids=fifo_exclude_ids,
                                idempotency_key=f"comp:{item.id}",
                            )
                            if res.get("event") in ("broker_unhealthy_alert", "broker_unhealthy_suppressed"):
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "券商暫時離線，保留於開盤補償佇列待重試", now
                                )
                                continue
                            if res.get("event") == "blocked_kill_switch":
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "緊急急停攔截，保留於開盤補償佇列待解除急停後處理", now
                                )
                                continue
                            if res.get("event") == "buy_blocked_insufficient_cash":
                                if res.get("block_code") == "insufficient_cash":
                                    item.cash_deferred = True
                                item.rested_et_date = item.rested_et_date or session.et_date_str
                                item.rested_during_real_rth = bool(
                                    item.rested_during_real_rth or session.can_execute_rth_now
                                )
                                self._restore_or_finalize_comp_item(
                                    item,
                                    "queued",
                                    str(res.get("reason") or "防違約安全閘門攔截，保留於佇列待自動恢復"),
                                    now,
                                )
                                continue
                            if res.get("event") == "order_rejected":
                                if self._requeue_after_broker_reject(
                                    item, now, str(res.get("message") or ""), "BUY", str(res.get("reject_category") or "")
                                ):
                                    continue  # red-team P1-10: temporary rejection keeps the intent
                                item.status = "failed"
                                item.planned_exec_qty = None
                                item.resolution_note = f"開盤買進補償遭券商拒單：{(res.get('order') or {}).get('note', '')}"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            self._finalize_executed_comp_with_shortfall(
                                item, qty, spot_receipt.dispatched_total(res), gap_desc, now, results,
                                is_unknown=bool(spot_receipt.uncertain_leg(res)), clear_cash_deferred=True,
                            )
                            results.append({"event": "compensation_executed", "item": item.model_dump(), "result": res})
                    except _KillSwitchBlockedOrder:
                        self._restore_or_finalize_comp_item(
                            item, "queued", "緊急急停攔截，保留於開盤補償佇列待解除急停後處理", now
                        )
                        continue
                    except _InsufficientFundsBlockedOrder as exc:
                        # P2-3 / R3 P2-3: Requeue ALL anti-default cash/balance/mismatch blocks during RTH;
                        # release reservation on `insufficient_cash` so affordable BUYs are never starved!
                        if exc.block_code == "insufficient_cash":
                            item.cash_deferred = True
                        item.rested_et_date = item.rested_et_date or session.et_date_str
                        item.rested_during_real_rth = bool(
                            item.rested_during_real_rth or session.can_execute_rth_now
                        )
                        self._restore_or_finalize_comp_item(item, "queued", str(exc), now)
                        continue
                    except MutationCancelledError:
                        # P2-3 (Round 5) & P1-1 (Round 6): Restore ONLY if zero order exists!
                        self._restore_or_finalize_comp_item(
                            item, "queued", "HTTP 請求逾時中止，保留於開盤補償佇列待下次執行", now
                        )
                        if results:
                            self._emit("compensation_flushed", {"count": len(results)})
                        raise
                    except sqlite3.OperationalError as exc:
                        # P1-1 (Round 7): Transient DB lock before submit restores to queued; post-submit finalizes!
                        outcome = self._restore_or_finalize_comp_item(
                            item, "queued", f"資料庫短暫鎖定（{exc}），保留於開盤補償佇列待下輪重試", now
                        )
                        if (
                            outcome in ("finalized_unknown", "error")
                            and item.source == "custom_etf"
                            and item.etf_basket_id
                        ):
                            paused_etf_baskets.add(item.etf_basket_id)
                        continue
                    except Exception as exc:
                        # P1-1 (Round 6 & 7): NEVER blindly requeue on arbitrary exceptions even if kill is active!
                        try:
                            existing_ord = self._find_existing_comp_order(item.id)
                        except Exception:
                            logger.exception(
                                "Failed checking existing order for buy compensation %s; leaving processing for next-tick repair",
                                item.id,
                            )
                            if item.source == "custom_etf" and item.etf_basket_id:
                                paused_etf_baskets.add(item.etf_basket_id)
                            continue
                        if existing_ord is not None and existing_ord.id not in self._unsent_rollback_queue:
                            if existing_ord.status == "rejected" and self._requeue_after_broker_reject(
                                item, now, str(exc), "BUY"
                            ):
                                continue  # red-team P1-10
                            was_unknown = self._finalize_comp_with_existing_order(item, existing_ord, now)
                            if was_unknown and item.source == "custom_etf" and item.etf_basket_id:
                                paused_etf_baskets.add(item.etf_basket_id)
                            continue
                        # Red-team P0-2 / P1-5: nothing reached the broker -> the intent waits, never `failed`
                        try:
                            self._requeue_comp_pre_submit(item, exc, now)
                        except Exception:
                            logger.exception("Failed re-queuing buy compensation %s", item.id)

                else:
                    try:
                        bot = None
                        effective_cost_floor: Optional[float] = None
                        if item.source == "bot":
                            bot = self.db.get_bot(item.bot_id or "")
                            if not bot or bot.total_shares <= 0:
                                item.status = "failed"
                                item.resolution_note = "機器人無可賣持倉"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            if (bot.is_paused or bot.status == "paused") and bot.pause_reason != "auto_reject_cooldown":
                                item.status = "cancelled_user"
                                item.resolution_note = "機器人已暫停，取消開盤賣出補償"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            # An off-hours trailing-stop trigger (often one thin print) must still hold at the open:
                            # intraday the stop only fires at/below the line, so never dump a position that has
                            # already recovered above it. Tier 3 stays armed and re-triggers normally.
                            if is_trailing_stop and bot.trailing_armed and bot.trailing_high_price > 0:
                                open_stop_line = round(
                                    bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2
                                )
                                if open_price > open_stop_line:
                                    item.status = "expired_unfilled"
                                    item.resolution_note = (
                                        f"開盤價 {self._cur()}{open_price:.2f} 已站回移動停利線 {self._cur()}{open_stop_line:.2f} 之上，"
                                        "非正規盤觸發失效，不賣出並續行追蹤停利"
                                    )
                                    item.resolved_at = now
                                    self.db.save_compensation_order(item)
                                    results.append(
                                        {"event": "trailing_stop_comp_released", "item": item.model_dump()}
                                    )
                                    continue
                            # Wave 2 (A2-comp): a take-profit is NEVER cancelled by a gap-down — it rests as a real limit
                            # at its floor (target, never below the round-trip cost) and is re-placed every trading day.
                            if not is_trailing_stop and item.leg_type == "tp_tier":
                                rt_cost_rate = self._effective_roundtrip_cost_rate(settings, bot.symbol)
                                live_cost_floor = (
                                    self._round_market_price(
                                        bot.avg_cost * (1.0 + rt_cost_rate),
                                        bot.symbol,
                                        "up",
                                        clamp_limits=False,
                                    )
                                    if (settings.protect_sell_avg_cost and bot.avg_cost > 0)
                                    else None
                                )
                                effective_cost_floor = max(
                                    float(item.min_sell_floor_price or 0.0),
                                    float(live_cost_floor or 0.0),
                                    float(item.original_trigger_price or 0.0),
                                ) or None

                        is_manual_lmt_sell = (
                            (item.source == "spot" or (item.source == "bot" and item.leg_type == "manual_bot"))
                            and item.order_type == "LMT"
                            and bool(item.min_sell_floor_price)
                        )
                        drop_pct = (
                            round(
                                ((item.original_trigger_price - open_price) / item.original_trigger_price)
                                * 100.0,
                                2,
                            )
                            if item.original_trigger_price > 0
                            else 0.0
                        )

                        is_best_open_sell = bool(item.source == "spot" and item.cap_mode == "best_open")
                        eff_slip = max(item.slippage_limit_pct, 0.5) if is_trailing_stop else item.slippage_limit_pct
                        if is_best_open_sell:
                            new_lmt = self._best_open_marketable_price(
                                item.symbol,
                                "SELL",
                                int(item.planned_exec_qty or item.quantity),
                                open_price,
                                attempt=0,
                                anchor_price=open_price,
                            )
                        else:
                            new_lmt = self._round_market_price(
                                open_price * (1.0 - eff_slip / 100.0),
                                item.symbol,
                                "down",
                                clamp_action="SELL",
                            )
                        sell_floor: Optional[float] = None
                        if not is_trailing_stop and not is_best_open_sell:
                            if is_manual_lmt_sell and item.min_sell_floor_price:
                                sell_floor = float(item.min_sell_floor_price)
                            elif item.source == "bot" and effective_cost_floor:
                                sell_floor = float(effective_cost_floor)
                            elif item.source == "custom_etf" and item.original_trigger_price > 0:
                                sell_floor = float(item.original_trigger_price) * (1.0 - item.max_drop_pct / 100.0)
                        resting_at_floor = False
                        preopen_user_floor = False
                        floor_px_opt: Optional[float] = None
                        if sell_floor:
                            floor_px = self._round_market_price(sell_floor, item.symbol, "up", clamp_limits=False)
                            floor_px_opt = floor_px
                            resting_at_floor = floor_px > new_lmt + 1e-9
                            new_lmt = max(new_lmt, floor_px)
                            if preopen and is_manual_intent and item.order_type == "LMT" and item.min_sell_floor_price:
                                # Red-team P1-9: 08:30 call auction — the user's own floor (raised to limit-down at
                                # most) goes in as is, never "reference - slippage"
                                ld_f, _lu_f = self._get_tw_price_limits(item.symbol)
                                new_lmt = max(floor_px, float(ld_f)) if (ld_f and ld_f > 0) else floor_px
                                new_lmt = self._round_market_price(new_lmt, item.symbol, "up", clamp_limits=False)
                                preopen_user_floor = True
                            if self.market == "TW":
                                _ld_s, lu_s = self._get_tw_price_limits(item.symbol)
                                if lu_s and lu_s > 0 and new_lmt > lu_s + 1e-9:
                                    self._restore_or_finalize_comp_item(
                                        item, "queued",
                                        f"{'今日參考價' if preopen else '開盤價'} {self._cur()}{open_price:,.2f}｜賣出底價 {self._cur()}{new_lmt:,.2f} 高於今日漲停 {self._cur()}{lu_s:,.2f}，跨日排隊待價位進入漲跌停範圍",
                                        now,
                                    )
                                    fresh_sw = self.db.get_compensation_order(item.id)
                                    if fresh_sw is not None and fresh_sw.status == "queued":
                                        fresh_sw.wait_code = "band_wait"
                                        self.db.save_compensation_order(fresh_sw)
                                    continue

                        if is_best_open_sell:
                            desc = f"開盤市價最佳賣出（開盤 {self._cur()}{open_price:,.2f}，保護限價 {self._cur()}{new_lmt:,.2f}，未成交自動調價）"
                        elif preopen_user_floor:
                            desc = f"台股盤前以指定限價 {self._cur()}{new_lmt:.2f} 直接掛出參與 09:00 開盤集合競價（成交價不低於限價）"
                        elif resting_at_floor:
                            desc = (
                                f"{'今日參考價' if preopen else '開盤價'} {self._cur()}{open_price:.2f} 低於賣出底價，改掛{'' if self._is_paper_broker() else '真實'}限價 {self._cur()}{new_lmt:.2f} 等反彈"
                                "（不取消、不降價，未成交每個交易日續掛）"
                            )
                        elif is_trailing_stop:
                            desc = (
                                f"移動停利開盤立即執行（開盤 {self._cur()}{open_price:.2f}，可成交限價 {self._cur()}{new_lmt:.2f}，"
                                f"原觸發 {self._cur()}{item.original_trigger_price:.2f}，變動 {-drop_pct:+.2f}%）"
                            )
                        elif open_price > item.original_trigger_price and item.original_trigger_price > 0:
                            gain_pct = round(
                                ((open_price - item.original_trigger_price) / item.original_trigger_price)
                                * 100.0,
                                2,
                            )
                            desc = (
                                f"{'今日參考價高於原觸發' if preopen else '開盤跳高'} +{gain_pct:.2f}%，改以更甜限價 {self._cur()}{new_lmt:.2f} 賣出"
                                f"（原觸發 {self._cur()}{item.original_trigger_price:.2f}）"
                            )
                        else:
                            desc = (
                                f"開盤賣出補償重定限價 {self._cur()}{new_lmt:.2f}"
                                f"（原觸發 {self._cur()}{item.original_trigger_price:.2f}，回落 -{max(drop_pct, 0.0):.2f}%）"
                            )

                        if self.db.cancel_comp_if_marked(item):
                            continue
                        if item.source == "spot":
                            eff_sell_tif: TifType = self._normalize_tif_for_market(item.tif)
                            res = self.place_spot_order(
                                SpotOrderRequest(
                                    symbol=item.symbol,
                                    action="SELL",
                                    order_type="LMT",
                                    tif=eff_sell_tif,
                                    quantity=int(item.planned_exec_qty or item.quantity),
                                    limit_price=new_lmt,
                                    note=f"開盤補償｜{desc}" + (f"｜{item.note}" if item.note else ""),
                                ),
                                bypass_rth_queue=True,
                                comp_id=item.id,
                                exclude_comp_ids=fifo_exclude_ids,
                                idempotency_key=f"comp:{item.id}",
                                mkt_reprice_anchor_price=open_price if is_best_open_sell else None,
                                orig_order_type=item.order_type,
                                reprice_attempts=0,
                            )
                            # P1-7 & Round 3 P1-1: Atomically finalize executed SELL item + deterministic remainder!
                            is_unk_ss = isinstance(res, dict) and bool(res.get("unknown"))
                            if is_unk_ss:
                                item.status = "failed"
                                item.resolution_note = (
                                    f"開盤賣出補償狀態不明（已鎖定待對帳，不重送）：{res.get('message') or ''}"
                                )
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                self._emit_compensation_failed(item, results)
                            else:
                                sent_q_ss = int(res.get("sent_quantity", item.quantity) if isinstance(res, dict) else item.quantity)
                                self._finalize_executed_comp_with_shortfall(
                                    item,
                                    item.quantity,
                                    sent_q_ss,
                                    desc,
                                    now,
                                    results,
                                    is_unknown=False,
                                    rem_status="queued",
                                )
                            results.append({"event": "compensation_executed", "item": item.model_dump(), "result": res})
                        elif item.source == "custom_etf":
                            res = self._execute_custom_etf_comp_leg(
                                item,
                                item.quantity,
                                new_lmt,
                                f"開盤補償｜{desc}",
                                exclude_comp_ids=fifo_exclude_ids,
                            )
                            ev_k = res.get("event")
                            if ev_k == "cancelled_user":
                                continue
                            if ev_k in ("broker_unhealthy_alert", "broker_unhealthy_suppressed"):
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "券商暫時離線，保留於開盤補償佇列待重試", now
                                )
                                continue
                            if ev_k == "blocked_kill_switch":
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "緊急急停攔截，保留於開盤補償佇列待解除急停後處理", now
                                )
                                continue
                            if ev_k in ("etf_missing", "constituent_missing", "insufficient_shares"):
                                item.status = "cancelled_user" if ev_k != "etf_missing" else "failed"
                                item.resolution_note = str(res.get("reason") or "自組 ETF 無可賣持股，取消賣出補償")
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            if ev_k in ("order_rejected", "order_unknown", "order_cancelled"):
                                self._finish_etf_comp_problem(item, res, now, paused_etf_baskets)
                                continue
                            # P1-7 & Round 3 P1-1: Atomically finalize executed ETF SELL item + deterministic remainder!
                            planned_es = int(res.get("planned_quantity", item.quantity) if isinstance(res, dict) else item.quantity)
                            sent_es = int(res.get("sent_quantity", planned_es) if isinstance(res, dict) else planned_es)
                            self._finalize_executed_comp_with_shortfall(
                                item,
                                planned_es,
                                sent_es,
                                desc,
                                now,
                                results,
                                is_unknown=False,
                                rem_status="queued",
                                label_prefix="自組ETF",
                            )
                            results.append({"event": "compensation_executed", "item": item.model_dump(), "result": res})
                        elif bot is not None:
                            tier = next((t for t in bot.tp_tiers if t.tier == item.leg_index), None)
                            qty = min(
                                item.quantity,
                                self._get_free_bot_sell_shares(bot, exclude_comp_id=item.id),
                            )
                            if qty <= 0:
                                if self.market == "TW" and self._t0_locked(bot_id=bot.id) > 0:
                                    self._restore_or_finalize_comp_item(
                                        item, "queued", "台股當日買進股數 T+0 不可賣，次一交易日 08:30 自動出場", now
                                    )
                                    continue
                                item.status = "cancelled_user"
                                item.resolution_note = "機器人目前無可賣自由股數"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            if qty != item.quantity:
                                item.status = "processing"
                                item.planned_exec_qty = qty
                                self.db.save_compensation_order(item)
                            if is_trailing_stop and tier is not None and bot.trailing_armed and not tier.exit_active:
                                # Legacy off-hours trailing row -> it IS the single `exiting` state now (A2)
                                tier.exit_active = True
                                tier.status = "exiting"
                                tier.reprice_attempts = max(int(tier.reprice_attempts or 0), 1)
                                self.db.save_bot(bot)
                            res = self._execute_sell_all_legs(
                                bot,
                                tier,
                                qty,
                                new_lmt,
                                f"開盤補償｜{desc}",
                                quote,
                                comp_id=item.id,
                                idempotency_key=f"comp:{item.id}",
                                resting=resting_at_floor or preopen_user_floor or preopen,
                                price_floor=floor_px_opt,
                            )
                            if res.get("event") in ("broker_unhealthy_alert", "broker_unhealthy_suppressed"):
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "券商暫時離線，保留於開盤補償佇列待重試", now
                                )
                                continue
                            if res.get("event") == "blocked_kill_switch":
                                self._restore_or_finalize_comp_item(
                                    item, "queued", "緊急急停攔截，保留於開盤補償佇列待解除急停後處理", now
                                )
                                continue
                            if res.get("event") == "disposition_reserve_failed":
                                self._restore_or_finalize_comp_item(item, "queued", str(res.get("reason") or "處置股預收券失敗"), now)
                                fresh_dr = self.db.get_compensation_order(item.id)
                                if fresh_dr is not None and fresh_dr.status == "queued":
                                    fresh_dr.wait_code = "disposition_reserve_failed"
                                    fresh_dr.next_retry_at = (datetime.now(timezone.utc) + timedelta(minutes=2)).isoformat()
                                    self.db.save_compensation_order(fresh_dr)
                                continue
                            if res.get("event") == "order_rejected":
                                if self._requeue_after_broker_reject(
                                    item, now, str(res.get("message") or ""), "SELL", str(res.get("reject_category") or "")
                                ):
                                    continue  # red-team P1-10: temporary rejection keeps the protective/manual intent
                                item.status = "failed"
                                item.planned_exec_qty = None
                                item.resolution_note = f"開盤賣出補償遭券商拒單：{res.get('message') or (res.get('order') or {}).get('note', '')}"
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                                continue
                            sent_bs = spot_receipt.dispatched_total(res)
                            if self.market == "TW" and sent_bs < int(item.quantity) and not spot_receipt.uncertain_leg(res):
                                # T+0-locked remainder: keeps waiting for the next 08:30 as its own reservation
                                self._finalize_executed_comp_with_shortfall(
                                    item, int(item.quantity), sent_bs, desc, now, results, is_unknown=False, rem_status="queued",
                                )
                                rem_c = self.db.get_compensation_order(f"{item.id}-rem")
                                if rem_c is not None and rem_c.status == "queued":
                                    rem_c.target_et_date = self._next_real_trading_date(date.fromisoformat(session.et_date_str)).isoformat()
                                    spot_receipt.schedule_tw_comp(rem_c, session)
                                    rem_c.wait_code = "t1_locked"
                                    self.db.save_compensation_order(rem_c)
                            else:
                                item.status = "executed"
                                item.resolution_note = desc
                                item.resolved_at = now
                                self.db.save_compensation_order(item)
                            results.append({"event": "compensation_executed", "item": item.model_dump(), "result": res})
                    except _KillSwitchBlockedOrder:
                        self._restore_or_finalize_comp_item(
                            item, "queued", "緊急急停攔截，保留於開盤補償佇列待解除急停後處理", now
                        )
                        continue
                    except MutationCancelledError:
                        # P2-3 (Round 5) & P1-1 (Round 6): Restore ONLY if zero order exists!
                        self._restore_or_finalize_comp_item(
                            item, "queued", "HTTP 請求逾時中止，保留於開盤補償佇列待下次執行", now
                        )
                        if results:
                            self._emit("compensation_flushed", {"count": len(results)})
                        raise
                    except sqlite3.OperationalError as exc:
                        # P1-1 (Round 7): Transient DB lock before submit restores to queued; post-submit finalizes!
                        outcome = self._restore_or_finalize_comp_item(
                            item, "queued", f"資料庫短暫鎖定（{exc}），保留於開盤補償佇列待下輪重試", now
                        )
                        if (
                            outcome in ("finalized_unknown", "error")
                            and item.source == "custom_etf"
                            and item.etf_basket_id
                        ):
                            paused_etf_baskets.add(item.etf_basket_id)
                        continue
                    except Exception as exc:
                        # P1-1 (Round 6 & 7): NEVER blindly requeue on arbitrary exceptions even if kill is active!
                        try:
                            existing_ord = self._find_existing_comp_order(item.id)
                        except Exception:
                            logger.exception(
                                "Failed checking existing order for sell compensation %s; leaving processing for next-tick repair",
                                item.id,
                            )
                            if item.source == "custom_etf" and item.etf_basket_id:
                                paused_etf_baskets.add(item.etf_basket_id)
                            continue
                        if existing_ord is not None and existing_ord.id not in self._unsent_rollback_queue:
                            if existing_ord.status == "rejected" and self._requeue_after_broker_reject(
                                item, now, str(exc), "SELL"
                            ):
                                continue  # red-team P1-10
                            was_unknown = self._finalize_comp_with_existing_order(item, existing_ord, now)
                            if was_unknown and item.source == "custom_etf" and item.etf_basket_id:
                                paused_etf_baskets.add(item.etf_basket_id)
                            continue
                        # Red-team P0-2 / P1-5: nothing reached the broker -> the intent waits, never `failed`
                        try:
                            self._requeue_comp_pre_submit(item, exc, now)
                        except Exception:
                            logger.exception("Failed re-queuing sell compensation %s", item.id)

            if results:
                self._emit("compensation_flushed", {"count": len(results)})
            return results

    # ---------- Custom Thematic ETF (Self-Made Basket ETF) ----------

    def get_bipartisan_etf_themes(self) -> list[dict[str, Any]]:
        """Return curated industry themes (US bipartisan themes or TW themes) enriched with current quotes.
        P2-10 & R2 P3-4: Bounded parallel warm-up across BOTH Paper and offline/degraded SinoPac/IBKR accounts!
        """
        theme_catalog = TW_ETF_THEMES if self.market == "TW" else BIPARTISAN_ETF_THEMES
        all_syms = sorted(
            {c["symbol"] for t in theme_catalog for c in t["constituents"]}
        )
        use_md_cache = isinstance(self.broker, PaperBroker) or (not self.broker.is_healthy())
        if all_syms:
            try:
                self.broker.prefetch_quotes(all_syms)
            except Exception:
                logger.exception("Prefetch quotes failed for ETF themes")
            if use_md_cache:
                try:
                    self.market_data.prefetch_quotes(all_syms, budget_sec=4.5)
                except Exception:
                    logger.exception("Parallel market_data prefetch failed for ETF themes")

        enriched: list[dict[str, Any]] = []
        for theme in theme_catalog:
            c_rows: list[dict[str, Any]] = []
            weighted_chg = 0.0
            for c in theme["constituents"]:
                q = (
                    self.market_data.get_cached_or_fallback_quote(c["symbol"])
                    if use_md_cache
                    else self.broker.get_quote(c["symbol"])
                )
                weighted_chg += (float(c["target_weight_pct"]) / 100.0) * float(q.change_pct or 0.0)
                c_rows.append(
                    {
                        **c,
                        "current_price": q.price,
                        "change_pct": q.change_pct,
                        "is_stale": q.is_stale,
                    }
                )
            enriched.append(
                {
                    **theme,
                    "market": self.market,
                    "currency": self.currency,
                    "day_change_pct": round(weighted_chg, 2),
                    "constituents": c_rows,
                }
            )
        return enriched

    def _order_et_date(self, o: OrderRecord) -> str:
        ord_et = o.effective_et_date or o.submitted_et_date or ""
        if not ord_et and o.created_at:
            try:
                mkt_tz = TW_TZ if self.market == "TW" else ET_TZ
                dt = datetime.fromisoformat(o.created_at)
                if dt.tzinfo is None:
                    dt = dt.replace(tzinfo=timezone.utc)
                ord_et = dt.astimezone(mkt_tz).date().isoformat()
            except Exception:
                ord_et = ""
        return ord_et

    def _get_etf_reserved_orders(
        self, etf_id: str, symbol: Optional[str] = None
    ) -> list[OrderRecord]:
        sym_u = symbol.upper().strip() if symbol else None
        out: list[OrderRecord] = []
        for o in self.db.list_open_orders() + self.db.list_needs_review_orders():
            if o.bot_id != etf_id or o.leg_type != "custom_etf":
                continue
            if sym_u and o.symbol.upper().strip() != sym_u:
                continue
            out.append(o)
        # Deduplicate by order id
        seen: set[str] = set()
        dedup: list[OrderRecord] = []
        for o in out:
            if o.id not in seen:
                seen.add(o.id)
                dedup.append(o)
        return dedup

    def _get_etf_tentative_orders(
        self, etf_id: str, symbol: Optional[str] = None
    ) -> list[OrderRecord]:
        """A missing prior-day price continues to protect its original owner."""
        sym_u = symbol.upper().strip() if symbol else None
        out: list[OrderRecord] = []
        for o in self.db.list_orders_needing_sync():
            if o.bot_id != etf_id or o.leg_type != "custom_etf" or not o.tentative_fill_price:
                continue
            if sym_u and o.symbol.upper().strip() != sym_u:
                continue
            out.append(o)
        return out

    def _get_etf_active_compensations(
        self, etf_id: str, symbol: Optional[str] = None
    ) -> list[QueuedCompensationOrder]:
        sym_u = symbol.upper().strip() if symbol else None
        active = (
            self.db.list_compensation_orders(status="queued")
            + self.db.list_compensation_orders(status="processing")
            + self.db.list_compensation_orders(status="resting_limit")
        )
        out: list[QueuedCompensationOrder] = []
        for c in active:
            if c.source != "custom_etf" or c.bot_id != etf_id:
                continue
            if sym_u and c.symbol.upper().strip() != sym_u:
                continue
            out.append(c)
        return out

    def _etf_order_flags(self, etf_id, reserved):
        unclear = (any(not etf_execution.confirmed_leg(self.db, o, for_exit=True)
                       for o in [*reserved, *self._get_etf_tentative_orders(etf_id)])
                   or any(c.source == "custom_etf" and c.bot_id == etf_id and c.wait_code == "unknown_reconcile"
                          and not etf_execution.confirmed_comp(self.db, c)
                          for c in self.db.list_compensation_orders(status="failed")))
        return {"has_pending_resume": bool(self.db.get_kv("etf_resume:" + etf_id)),
                "has_cancellable_remainder": bool(self.db.cancellable_etf_remainders(etf_id)),
                "has_unclear_orders": unclear}

    def _retire_pending_resume(self, etf_id, reason="cancelled", *, quotes_map=None):
        """Retire unsent legs and the original receipt in the same transaction."""
        marker = "etf_resume:" + etf_id
        with self.db.atomic():
            key = self.db.get_kv(marker)
            if not key:
                return False
            plan = self.db.get_idempotency_result(key)
            if not plan or plan.get("etf_id") != etf_id or plan.get("kind") not in (
                    "custom_etf_trade", "custom_etf_trade_plan"):
                raise spot_receipt.OrderConflict("無法核對原籃子續送紀錄，請先核對原委託。")
            existing = self.db.find_orders_by_idempotency_prefix(key + "|etf|")
            previous = plan.get("result") or {}
            cached = previous.get("etf") or {}
            try:
                etf = self.db.get_custom_etf_checked(etf_id)
            except CorruptRowError:
                etf = None
            if etf is None:
                # A damaged owner must not trap an explicitly cancelled plan.
                # Only the cached label and ID are needed to replay its receipts.
                etf = CustomETF.model_construct(id=etf_id, ticker=previous.get("ticker") or etf_id)
                quotes_map = None
            self.db.delete_kv(marker)
            result = self._build_custom_etf_trade_replay(
                etf, existing, plan["action"], reason, plan["planned_legs"],
                quotes_map=quotes_map, cached_etf=cached if quotes_map is None else None, reject_empty=False,
            )
            result.pop("idempotent_replay", None)
            plan.update(kind="custom_etf_trade", result=result, resume_from=len(plan["planned_legs"]),
                        waiting=None, cancelled=result["cancelled"], resumable=False, event=result["event"])
            self.db.save_idempotency_result(key, plan)
            return True

    def cancel_custom_etf_compensations(self, etf_id: str) -> dict[str, Any]:
        """Cancel all `queued` and `resting_limit` off-hours compensation orders for a Custom ETF
        (atomically under `_mutation_lock`; NEVER cancels in-flight `processing` items).
        P3-3: Still allows cancelling by `etf_id` even if the ETF row is corrupt so cash/share
        reservations are never trapped behind HTTP 500!
        """
        with self._mutation_lock("cancel_custom_etf_compensations"):
            etf_label = etf_id
            etf_exists = False
            try:
                etf = self.db.get_custom_etf_checked(etf_id)
                if etf is not None:
                    etf_exists = True
                    etf_label = etf.ticker
            except CorruptRowError as cre:
                etf_exists = True
                etf_label = cre.label or etf_id
                self._report_corrupt_custom_etfs(
                    [{"etf_id": cre.row_id, "ticker": cre.label, "error": str(cre.cause)}]
                )
            active_comps = self._get_etf_active_compensations(etf_id)
            if not etf_exists and not active_comps and not self.db.cancellable_etf_remainders(etf_id):
                raise ValueError("找不到該自組 ETF")
            with self.db.atomic():
                rem_cancelled = len(self.db.cancellable_etf_remainders(etf_id))
                cancelled = self.db.cancel_compensation_orders_for_bot(
                    etf_id,
                    f"使用者手動取消自組 ETF {etf_label} 預約開盤補償單",
                    leg_type="custom_etf",
                )
                retired = self._retire_pending_resume(etf_id)
            if cancelled or retired or rem_cancelled:
                self._emit("compensation_resolved", {"etf_id": etf_id, "cancelled": cancelled,
                                                     "cancelled_remainder_count": rem_cancelled,
                                                     "resume_cancelled": retired})
            return {"cancelled": cancelled + int(retired) + rem_cancelled, "etf_id": etf_id,
                    "cancelled_remainder_count": rem_cancelled,
                    "cancelled_count": cancelled, "resume_cancelled": retired}

    def _get_free_etf_sell_shares(
        self,
        etf: CustomETF,
        symbol: str,
        exclude_comp_id: Optional[str] = None,
    ) -> int:
        sym = symbol.upper().strip()
        const = next((c for c in etf.constituents if c.symbol == sym), None)
        if const is None or const.shares <= 0:
            return 0
        reserved = 0
        for o in self._get_etf_reserved_orders(etf.id, sym):
            if o.action == "SELL" and o.status in RESERVED_ORDER_STATUSES:
                reserved += max(int(o.quantity) - int(o.filled_quantity or 0), 0)
        for comp in self._get_etf_active_compensations(etf.id, sym):
            if exclude_comp_id and comp.id == exclude_comp_id:
                continue
            if comp.action == "SELL":
                reserved += max(int(comp.quantity or 0), 0)
        if self.market == "TW":
            # Wave 2 (A3): constituent shares bought today are T+0 locked until the next trading day
            free_t1 = max(const.shares - reserved - self._t0_locked(custom_etf_id=etf.id, symbol=sym), 0)
            return self._t1_cap(free_t1, sym)
        return max(const.shares - reserved, 0)

    def _execute_custom_etf_comp_leg(
        self,
        item: QueuedCompensationOrder,
        qty: int,
        limit_price: float,
        note_desc: str,
        *,
        exclude_comp_ids: Optional[set[str]] = None,
    ) -> dict[str, Any]:
        """Execute a single claimed Custom ETF compensation leg at RTH open (or resting rebound)
        with full kill-switch, broker-health, anti-default buying-power, and free-share guards.
        """
        if self.db.cancel_comp_if_marked(item):
            return {"event": "cancelled_user"}
        etf = self.db.get_custom_etf_checked(item.bot_id or "")
        if not etf:
            return {"event": "etf_missing", "reason": "自組 ETF 已不存在"}
        sym = item.symbol.upper().strip()
        const = next((c for c in etf.constituents if c.symbol == sym), None)
        if const is None:
            return {"event": "constituent_missing", "reason": f"成分股 {sym} 已自自組 ETF 移除"}

        settings = self.db.get_settings()
        if self.is_kill_switch_active(settings):
            return {"event": "blocked_kill_switch", "reason": "緊急急停啟動"}
        unhealthy_ev = self._check_broker_healthy_for_order()
        if unhealthy_ev is not None:
            return unhealthy_ev

        act: Literal["BUY", "SELL"] = "BUY" if item.action == "BUY" else "SELL"
        eff_tif: TifType = self._normalize_tif_for_market(item.tif)
        eff_limit_price = self._round_market_price(
            limit_price, sym, "up" if act == "BUY" else "down", clamp_action=act
        )
        step = etf_execution.quantity_step(self.market, eff_tif)
        eff_qty = int(qty) // step * step
        if act == "BUY":
            if eff_qty <= 0:
                return {"event": "invalid_qty", "reason": "開盤重算後股數為 0"}
            _, _, other_open_buy_gross = self._get_buy_reservations(
                exclude_comp_id=item.id,
                exclude_comp_ids=exclude_comp_ids,
            )
            est_fees = self._calc_fees(
                "BUY", eff_qty, eff_limit_price, extra_monthly_vol_usd=other_open_buy_gross, symbol=sym, tif=eff_tif
            )
            leg_gate = self._evaluate_buy_cash_gate(
                est_fees.buy_cash_reserve_net,
                candidate_gross_usd=est_fees.gross_order_value_usd,
                exclude_comp_id=item.id,
                exclude_comp_ids=exclude_comp_ids,
                symbol=sym,
                notify_on_block=True,
                respect_fail_cache=True,
            )
            if not leg_gate["allowed"]:
                return {
                    "event": "buy_blocked_insufficient_cash",
                    "block_code": str(leg_gate.get("block_code") or "insufficient_cash"),
                    "reason": str(leg_gate.get("reason") or "防違約安全閘門攔截，保留於佇列待自動恢復"),
                }
        else:
            free_sh = self._get_free_etf_sell_shares(etf, sym, exclude_comp_id=item.id)
            eff_qty = min(eff_qty, free_sh) // step * step
            if eff_qty <= 0:
                return {"event": "insufficient_shares", "reason": f"自組 ETF {etf.ticker} 成分股 {sym} 目前無可賣自由股數"}
            if eff_qty != item.quantity:
                item.status = "processing"
                item.planned_exec_qty = eff_qty
                self.db.save_compensation_order(item)
            est_fees = self._calc_fees("SELL", eff_qty, eff_limit_price, symbol=sym, tif=eff_tif)

        session = self.get_market_session()
        now = utc_now_iso()
        note_prefix = (
            f"自組ETF {etf.ticker} {'買進' if act == 'BUY' else '賣出'}"
            + ("(再平衡)" if item.etf_trade_action == "REBALANCE" else "")
            + f" | {note_desc}"
        )
        if item.note:
            note_prefix = f"{note_prefix} | {item.note}"

        leg_idx = next((i for i, c in enumerate(etf.constituents) if c.symbol == sym), item.leg_index)
        tw_plan = self._optimize_tw_legs(act, eff_qty, eff_limit_price, sym, order_type="LMT", tif=eff_tif)
        tw_legs = tw_plan.get("legs") or [{"quantity": eff_qty, "order_lot": "US"}]
        sub_specs = (
            [
                (
                    li,
                    int(leg["quantity"]),
                    f" | 整股＋零股分單 {li + 1}/{len(tw_legs)}（{'整股' if leg.get('order_lot') == 'Common' else '零股'}）",
                )
                for li, leg in enumerate(tw_legs)
            ]
            if (self.market == "TW" and len(tw_legs) > 1)
            else [(0, eff_qty, "")]
        )
        sub_events: list[dict[str, Any]] = []

        for sub_i, sub_qty, sub_tag in sub_specs:
            sub_note_prefix = f"{note_prefix}{sub_tag}"
            sub_idem = f"comp:{item.id}" if len(sub_specs) == 1 else f"comp:{item.id}|twleg|{sub_i}"
            sub_tw_lot: Optional[Literal["Common", "IntradayOdd"]] = (
                ("IntradayOdd" if sub_qty < 1000 else "Common") if self.market == "TW" else None
            )
            sub_est = self._calc_fees(
                act,
                sub_qty,
                eff_limit_price,
                symbol=sym,
                order_type="LMT",
                tif=eff_tif,
                actual_order_lot=sub_tw_lot,
            )
            if act == "BUY" and (item.budget_cap_usd > 0 or item.basket_budget_usd is not None):
                other = 0 if self.market == "TW" else self._get_buy_reservations(exclude_comp_id=item.id)[2]
                if (etf_execution.part_cost(self, item, sub_qty, eff_limit_price, other)
                        > etf_execution.available_budget(self, item, other)):
                    if sub_events:
                        break
                    return {"event": "invalid_qty", "reason": "含手續費超過成分股或籃子預算"}
            order = OrderRecord(
                id=f"ord-{uuid.uuid4().hex[:8]}",
                broker_order_id="",
                broker_type=self.broker.broker_type,
                bot_id=etf.id,
                bot_name=f"自組ETF {etf.ticker}",
                leg_type="custom_etf",
                leg_index=leg_idx,
                comp_id=item.id,
                etf_basket_id=item.etf_basket_id,
                idempotency_key=sub_idem,
                symbol=sym,
                action=act,
                order_type="LMT",
                tif=eff_tif,
                quantity=sub_qty,
                filled_quantity=0,
                cum_filled_value_usd=0.0,
                booked_fee_usd=0.0,
                limit_price=eff_limit_price,
                fill_price=None,
                notional_usd=sub_est.gross_order_value_usd,
                fee_usd=sub_est.total_fees_usd,
                status="pending_submit",
                submitted_et_date=session.et_date_str,
                effective_et_date=self._effective_order_date_for_session(session),
                note=sub_note_prefix,
                created_at=now,
                updated_at=now,
            )
            check_mutation_cancelled(f"etf_comp_pre_save_{sym}_{sub_i}")
            if self.is_kill_switch_active():
                if not sub_events:
                    return {"event": "blocked_kill_switch", "reason": "緊急急停啟動"}
                break
            with self.db.atomic():
                if self.db.cancel_comp_if_marked(item):
                    return {"event": "cancelled_user"}
                self.db.save_order(order)

            try:
                res = self._submit_order(
                    BrokerOrderRequest(
                        symbol=sym,
                        action=act,
                        quantity=sub_qty,
                        limit_price=eff_limit_price,
                        order_type="LMT",
                        tif=eff_tif,
                    ),
                    order_id=order.id,
                    exclude_comp_id=item.id,
                    exclude_comp_ids=exclude_comp_ids,
                )
                unconfirmed = etf_execution.record_placement(self, order, res)
            except _KillSwitchBlockedOrder as exc:
                self._rollback_unsent_order(order.id)
                if not sub_events:
                    return {"event": "blocked_kill_switch", "reason": str(exc)}
                break
            except _InsufficientFundsBlockedOrder as exc:
                self._rollback_unsent_order(order.id)
                if not sub_events:
                    return {
                        "event": "buy_blocked_insufficient_cash",
                        "block_code": exc.block_code,
                        "reason": str(exc),
                    }
                break
            except MutationCancelledError:
                self._rollback_unsent_order(order.id)
                raise

            now_after = utc_now_iso()
            bid = (res.broker_order_id or "").strip()
            if item.etf_trade_action == "REBALANCE" and (failure := etf_execution.initial_sell_failure(self, order, res)):
                order.status, order.broker_order_id = failure, bid
                order.updated_at = now_after
                order.note = f"{sub_note_prefix} | 再平衡賣單零成交終止，未續送買單"
                self.db.save_order(order)
                return {"event": "order_" + failure, "order": order.model_dump(), "message": order.note}
            is_ambig = res.status == "unknown" or (res.status in ("submitted", "filled") and not bid)
            if is_ambig or unconfirmed:
                order.status = "unknown"
                order.broker_order_id = bid
                order.updated_at = now_after
                order.note = f"{sub_note_prefix} | {res.message or '回應狀態不明'}"
                self.db.save_order(order)
                ev_u = {
                    "event": "order_unknown",
                    "order": order.model_dump(),
                    "reason": res.message or f"自組 ETF {etf.ticker} 開盤補償委託 {sym} 結果不明，已鎖定待對帳",
                }
                self._emit("order_unknown", ev_u)
                self._push_notifications([ev_u])
                return ev_u

            if res.status == "rejected":
                order.status = "rejected"
                order.reject_category = classify_rejection(res.message or "", getattr(res, "error_code", ""))
                order.broker_order_id = bid or f"REJ-{uuid.uuid4().hex[:6]}"
                order.updated_at = now_after
                order.note = f"{sub_note_prefix} | {res.message or '券商拒單'}"
                self.db.save_order(order)
                ev_r = {
                    "event": "order_rejected",
                    "order": order.model_dump(),
                    "message": res.message or "券商拒絕委託",
                }
                self._emit("order_rejected", ev_r)
                self._push_notifications([ev_r])
                if not sub_events:
                    return ev_r
                break

            fill_p = res.fill_price or eff_limit_price
            fees = self._calc_fees(
                act,
                sub_qty,
                fill_p,
                exclude_order_id=order.id,
                symbol=sym,
                order_type="LMT",
                tif=eff_tif,
                actual_order_lot=sub_tw_lot,
            )
            cur_sym = "NT$" if self.currency == "TWD" else "$"
            note_full = (
                f"{sub_note_prefix} | 手續費 {cur_sym}{fees.commission_usd:.2f}"
                + (f" + 證交稅 {cur_sym}{fees.tax_usd:.2f}" if fees.tax_usd > 0 else "")
                + (f" + TAF {self._cur()}{fees.taf_fee_usd:.2f}" if fees.taf_fee_usd > 0 else "")
                + (f" + SEC {self._cur()}{fees.sec_fee_usd:.2f}" if fees.sec_fee_usd > 0 else "")
                + f" | {'實扣' if act == 'BUY' else '實拿'} {cur_sym}{fees.net_settlement_usd:,.2f}"
            )

            if res.status == "submitted":
                order.broker_order_id = bid
                order.status = "submitted"
                order.notional_usd = fees.gross_order_value_usd
                order.fee_usd = fees.total_fees_usd
                order.note = note_full
                order.updated_at = now_after
                self.db.save_order(order)
                if act == "BUY" and self._has_cash_block_state():
                    rec_g = self._evaluate_buy_cash_gate(
                        0.0, force_refresh_broker=False, notify_on_block=False, read_only=True
                    )
                    self._maybe_emit_buy_cash_recovered(rec_g, symbol=sym)
                ev_s = {"event": "order_submitted", "order": order.model_dump(), "fees": fees.model_dump()}
                self._emit("order_submitted", ev_s)
                sub_events.append(ev_s)
                continue

            # Synchronous fill (Paper) — single BEGIN IMMEDIATE atomic transaction!
            with self.db.atomic():
                etf_cur = self.db.get_custom_etf_checked(etf.id) or etf
                order.broker_order_id = bid
                order.status = "filled"
                order.filled_quantity = sub_qty
                order.cum_filled_value_usd = ledger_number(fill_p, sub_qty, 1, 4)
                order.fill_price = fill_p
                order.notional_usd = fees.gross_order_value_usd
                order.fee_usd = fees.total_fees_usd
                order.booked_fee_usd = fees.total_fees_usd
                order.note = note_full
                order.updated_at = now_after
                self.db.save_order(order)
                self.db.require_new_order_fill(
                    order_id=order.id,
                    broker_order_id=bid,
                    symbol=sym,
                    action=act,
                    delta_qty=sub_qty,
                    cum_filled_qty=sub_qty,
                    fill_price=fill_p,
                    notional_usd=fees.gross_order_value_usd,
                    fee_usd=fees.total_fees_usd,
                    created_at=now_after,
                    time_verified=False,
                )
                self._apply_custom_etf_fill(
                    etf_cur,
                    order,
                    sub_qty,
                    fill_p,
                    delta_gross_usd=fees.gross_order_value_usd,
                    delta_fee_usd=fees.total_fees_usd,
                )
            if act == "BUY" and self._has_cash_block_state():
                rec_g = self._evaluate_buy_cash_gate(
                    0.0, force_refresh_broker=False, notify_on_block=False, read_only=True
                )
                self._maybe_emit_buy_cash_recovered(rec_g, symbol=sym)
            ev_f = {"event": "order_filled", "order": order.model_dump(), "fees": fees.model_dump()}
            self._emit("order_filled", ev_f)
            sub_events.append(ev_f)

        sent_total_qty = sum(int((ev.get("order") or {}).get("quantity") or 0) for ev in sub_events)
        failed_total_qty = max(eff_qty - sent_total_qty, 0)
        if len(sub_events) == 1 and failed_total_qty == 0:
            return {
                **sub_events[0],
                "planned_quantity": eff_qty,
                "sent_quantity": sent_total_qty,
                "failed_quantity": 0,
            }
        return {
            **(sub_events[0] if sub_events else {"event": "order_rejected", "message": "無子單執行"}),
            "planned_quantity": eff_qty,
            "sent_quantity": sent_total_qty,
            "failed_quantity": failed_total_qty,
            "split_legs_count": len(sub_events),
            "split_events": sub_events,
        }

    def _effective_base_price_et_date(self) -> str:
        """R3-P3-1 / R3-P2-1: Effective NYSE trading date whose 09:30 ET open has occurred (previous trading day
        before 09:30 ET or on weekends/holidays so ex-date splits are never missed!).
        """
        return effective_market_et_date_for_session(self.get_market_session())

    def _quote_effective_et_date(self, q: Optional[Quote], fallback_et_date: str) -> str:
        """R4-P2-2 / R5-P2-3 / R5-P3-1: Derive each quote's own split-applicable NYSE session date:
        - Paper manual overrides or static placeholders (`snapshot`/`fallback`) use `fallback_et_date`
          (previous NYSE trading day before 09:30 ET).
        - Real market quotes (`shioaji_us`/`yahoo`) use `quote_trade_et_date_from_iso(q.timestamp)`
          (>= 04:00 ET pre-market/RTH/after-hours on a trading day -> that day; older closing prices -> prior day!).
        - For Yahoo quotes, also takes `max(trade_date, q.split_adjusted_through_date)` so restated Yahoo quotes
          carrying a prior trade timestamp still reflect the response's ex-date split!
        - Clamps against `session.et_date_str` (today's ET calendar date) so frozen tests never exceed today's date
          while real 04:00-09:29 ET pre-market trades are NOT wrongly clamped back to Friday!
        """
        if q is None or q.is_override or q.source in ("snapshot", "fallback"):
            return fallback_et_date
        if self.market == "TW":
            parsed = effective_market_tw_date_from_iso(q.timestamp) if q.timestamp else ""
        else:
            parsed = quote_trade_et_date_from_iso(q.timestamp) if q.timestamp else ""
        if q.source == "yahoo":
            sp_thru = (q.split_adjusted_through_date or "").strip()
            if sp_thru and (not parsed or sp_thru > parsed):
                parsed = sp_thru
        if not parsed:
            return fallback_et_date
        cal_et_d = (self.get_market_session().et_date_str or "").strip() or fallback_et_date
        if cal_et_d and parsed > cal_et_d:
            return cal_et_d
        return parsed

    @staticmethod
    def _classify_quote_base_source(q: Optional[Quote]) -> str:
        """R5-P2-2: Classify base price provenance (`override`, `yahoo`, `shioaji_us`, `shioaji_tw`, or `snapshot`)."""
        if q is None:
            return "snapshot"
        if q.is_override:
            return "override"
        if q.source in ("yahoo", "shioaji_us", "shioaji_tw"):
            return q.source
        return "snapshot"

    def _resolve_404_removal_price(
        self, q: Optional[Quote], raw_base_p: float
    ) -> tuple[float, str, bool]:
        """R5-P2-1: Resolve confirmed 404/delisted constituent settlement price.
        Strictly ignores placeholder quotes (`source in ('snapshot', 'fallback')`) and overrides so a restart
        never substitutes a fabricated $100 placeholder! Falls back cleanly to stored `raw_base_p`.
        """
        if (
            q is not None
            and math.isfinite(q.price)
            and q.price > 0
            and not q.is_override
            and q.source in ("shioaji_us", "shioaji_tw", "yahoo")
        ):
            p = float(q.price)
            return p, f"最後真實報價 {self._cur()}{p:.2f}", True
        return raw_base_p, f"原基準價 {self._cur()}{raw_base_p:.2f}", False

    @staticmethod
    def _get_etf_symbol_base_date(etf: CustomETF, symbol: str) -> str:
        """R4-P2-2: Return immutable per-symbol base price ET date (falling back ONLY to `etf.base_prices_date`,
        NEVER to mutable `etf.updated_at`!).
        """
        sym = symbol.upper().strip()
        if etf.base_prices_dates:
            per_sym = (etf.base_prices_dates.get(sym) or "").strip()
            if per_sym:
                return per_sym
        return (etf.base_prices_date or "").strip()

    def _require_split_verification(self) -> bool:
        """Non-paper brokers AND live-Yahoo paper accounts require verified split sync whenever sessions have
        elapsed since `base_prices_date`. Pure offline Paper sandbox (`enable_live_yahoo=False`) does not.
        """
        return bool((not self._is_paper_broker()) or self.market_data.enable_live_yahoo)

    def _get_split_adjusted_base_price_checked(
        self,
        etf: CustomETF,
        symbol: str,
        *,
        required_et_date: str = "",
        until_et_date: str = "",
    ) -> tuple[float, float, bool]:
        """R2-P2-3 / R3-P2-1 / R3-P2-2 / R4-P2-2: Return `(adjusted_base_price, split_factor, split_verified)`
        using ONLY immutable per-symbol `base_prices_dates[symbol]` / `base_prices_date` (NEVER `updated_at`!),
        and applying ONLY splits in `(since_d, until_et_date]` when `until_et_date` is specified!
        """
        raw_p = float(etf.base_prices.get(symbol) or 0.0)
        if raw_p <= 0 or not math.isfinite(raw_p):
            return 0.0, 1.0, True
        since_d = self._get_etf_symbol_base_date(etf, symbol)
        if not since_d:
            return raw_p, 1.0, False
        req_d = (required_et_date or "").strip() or self._effective_base_price_et_date()
        factor, verified = self.market_data.get_split_factor_checked(
            symbol,
            since_d,
            required_et_date=req_d,
            until_et_date=until_et_date,
            require_verified=self._require_split_verification(),
        )
        if factor > 0 and math.isfinite(factor):
            return raw_p / factor, factor, verified
        return raw_p, 1.0, verified

    def _evaluate_etf_virtual_nav(
        self,
        etf: CustomETF,
        quotes_map: dict[str, Quote],
        *,
        bypass_404_syms: Optional[set[str]] = None,
    ) -> tuple[float, float, bool, list[str], list[str]]:
        """R2-1 / Phase 6 P2-4 / R2-P2-3 / R3-P2-1 / R4-P2-2: Chain-linked virtual NAV (inception = 100.0)
        using each quote's OWN session date (`until_et_date = quote_et_date`) so stale pre-split quotes never
        get divided by today's ex-date split! Holds `base_nav` whenever ANY constituent lacks a usable quote
        OR lacks verified split status.
        """
        req_d = self._effective_base_price_et_date()
        bypass = bypass_404_syms or set()
        nav_ratio_sum = 0.0
        nav_weight_sum = 0.0
        missing_quote_syms: list[str] = []
        missing_base_price_syms: list[str] = []
        unverified_split_syms: list[str] = []

        for c in etf.constituents:
            raw_p = float(etf.base_prices.get(c.symbol) or 0.0)
            if raw_p <= 0 or not math.isfinite(raw_p):
                if c.symbol not in bypass:
                    # Phase 11 R3 P2-A: Count unanchored constituents as neutral 1.0x at their full target weight
                    # so a 10% holding doubling adds +10% (NAV 110), NOT +100% (NAV 200), while still marking
                    # `nav_held=True` (`nav_verified=False`) until all constituents are seeded!
                    missing_base_price_syms.append(c.symbol)
                    nav_ratio_sum += c.target_weight_pct / 100.0
                    nav_weight_sum += c.target_weight_pct / 100.0
                continue
            q = quotes_map.get(c.symbol)
            if c.symbol in bypass:
                # R5-P2-1: Confirmed 404/delisted ticker removal — strictly ignore `snapshot`/`fallback` placeholders!
                use_p, _lbl, used_real = self._resolve_404_removal_price(q, raw_p)
                if used_real:
                    q_et_d = self._quote_effective_et_date(q, req_d)
                    base_p, _fac, _ok = self._get_split_adjusted_base_price_checked(
                        etf, c.symbol, required_et_date=req_d, until_et_date=q_et_d
                    )
                else:
                    # Neutral 1.0x contribution using stored base price when no real market quote survives restart
                    base_p = raw_p
                if base_p > 0:
                    nav_ratio_sum += (c.target_weight_pct / 100.0) * (use_p / base_p)
                    nav_weight_sum += c.target_weight_pct / 100.0
                continue

            if not self._is_quote_usable_for_valuation(q):
                missing_quote_syms.append(c.symbol)
                _bp, _fac, split_ok = self._get_split_adjusted_base_price_checked(
                    etf, c.symbol, required_et_date=req_d
                )
                if not split_ok:
                    unverified_split_syms.append(c.symbol)
                continue
            assert q is not None
            q_et_d = self._quote_effective_et_date(q, req_d)
            base_p, _factor, split_ok = self._get_split_adjusted_base_price_checked(
                etf, c.symbol, required_et_date=req_d, until_et_date=q_et_d
            )
            if not split_ok:
                unverified_split_syms.append(c.symbol)
            elif (
                q_et_d > req_d
                and not q.is_override
                and q.source not in ("yahoo", "snapshot", "fallback")
            ):
                # R6-P2-1: Pre-market 04:00-09:29 ET quote dated later than `req_d`: cross-check against Yahoo's
                # latest price so an ex-date pre-market post-split print (before Yahoo posts the split!) is marked
                # unverified instead of showing a false ~55 NAV!
                yq = self.market_data.get_latest_yahoo_quote_no_network(c.symbol)
                if yq is None:
                    if self.market_data.enable_live_yahoo:
                        unverified_split_syms.append(c.symbol)
                else:
                    div_ratio = self._compute_live_vs_yahoo_divergence_ratio(
                        c.symbol, q, yq, req_d
                    )
                    if div_ratio >= 1.35:
                        unverified_split_syms.append(c.symbol)
            if base_p > 0:
                nav_ratio_sum += (c.target_weight_pct / 100.0) * (q.price / base_p)
                nav_weight_sum += c.target_weight_pct / 100.0

        if missing_quote_syms or unverified_split_syms:
            saved_nav = round(etf.base_nav, 2)
            return saved_nav, round(saved_nav - 100.0, 2), True, missing_quote_syms, unverified_split_syms

        # Phase 11 P2-3 Case A: If ZERO constituents have a valid base price (`nav_weight_sum <= 0`),
        # NAV is NOT anchored to real market prices -> mark `nav_held=True` (`nav_verified=False`)!
        if nav_weight_sum <= 0:
            saved_nav = round(etf.base_nav, 2)
            all_missing_bp = missing_base_price_syms or [c.symbol for c in etf.constituents]
            return saved_nav, round(saved_nav - 100.0, 2), True, all_missing_bp, unverified_split_syms

        virtual_nav = round(etf.base_nav * (nav_ratio_sum / nav_weight_sum), 2)
        nav_return_pct = round(virtual_nav - 100.0, 2)
        # Phase 11 R2 P2-A: If ONLY SOME constituents have base prices (`missing_base_price_syms` non-empty),
        # keep chain-linked `virtual_nav` for lazy-rebase continuity, but ALWAYS mark `nav_held=True`
        # (`nav_verified=False`) so partially-anchored ETFs NEVER report verified NAV until fully seeded!
        if missing_base_price_syms:
            return virtual_nav, nav_return_pct, True, missing_base_price_syms, []
        return virtual_nav, nav_return_pct, False, [], []

    def _compute_etf_virtual_nav_detailed(
        self, etf: CustomETF, quotes_map: dict[str, Quote]
    ) -> tuple[float, float, bool]:
        virtual_nav, nav_return_pct, nav_held, _, _ = self._evaluate_etf_virtual_nav(etf, quotes_map)
        return virtual_nav, nav_return_pct, nav_held

    def _compute_live_vs_yahoo_divergence_ratio(
        self, symbol: str, q: Quote, yq: Quote, eff_date: str
    ) -> float:
        """Compute split-adjusted ratio `max(adj_live, adj_yahoo) / min(adj_live, adj_yahoo)` between a live
        broker quote and Yahoo's latest real quote after accounting for any known split between their dates.
        """
        q_et_d = self._quote_effective_et_date(q, eff_date)
        y_et_d = self._quote_effective_et_date(yq, eff_date)
        adj_live = float(q.price)
        adj_yahoo = float(yq.price)
        if q_et_d < y_et_d:
            inter_f, _ = self.market_data.get_split_factor_checked(
                symbol, q_et_d, until_et_date=y_et_d, require_verified=False
            )
            if inter_f > 0 and math.isfinite(inter_f):
                adj_live = adj_live / inter_f
        elif y_et_d < q_et_d:
            inter_f, _ = self.market_data.get_split_factor_checked(
                symbol, y_et_d, until_et_date=q_et_d, require_verified=False
            )
            if inter_f > 0 and math.isfinite(inter_f):
                adj_yahoo = adj_yahoo / inter_f
        if adj_live > 0 and adj_yahoo > 0:
            return max(adj_live, adj_yahoo) / min(adj_live, adj_yahoo)
        return 1.0

    def _check_live_vs_yahoo_price_divergence(
        self,
        symbols: list[str],
        quotes_map: dict[str, Quote],
        eff_date: str,
        *,
        action_label: str = "調整權重",
        bypass_syms: Optional[set[str]] = None,
    ) -> None:
        """R4-P2-2 / R5-P2-3: Shared guard used by BOTH `create_custom_etf` AND `_rebase_custom_etf_nav`:
        blocks whenever a live broker quote differs from Yahoo's latest real quote by a split-like ratio
        (>= 1.35x) even after accounting for any already-known split between their respective quote dates!
        """
        skip = bypass_syms or set()
        for sym in symbols:
            if sym in skip:
                continue
            q = quotes_map.get(sym)
            if not self._is_quote_usable_for_valuation(q) or q is None or q.is_override:
                continue
            if q.source in ("yahoo", "snapshot", "fallback"):
                continue
            yq = self.market_data.get_latest_yahoo_quote_no_network(sym)
            if yq is None or yq.price <= 0:
                continue
            div_ratio = self._compute_live_vs_yahoo_divergence_ratio(sym, q, yq, eff_date)
            if div_ratio >= 1.35:
                raise ValueError(
                    f"成分股 {sym} 即時報價 ({self._cur()}{q.price:.2f}) 與 Yahoo 最新價格 ({self._cur()}{yq.price:.2f}) "
                    f"差距達 {div_ratio:.2f} 倍（疑似尚未同步拆合股事件或報價異常），為避免毀損歷史淨值暫時禁止{action_label}"
                )

    def _check_rebase_price_split_divergence(
        self,
        etf: CustomETF,
        quotes_map: dict[str, Quote],
        eff_date: str,
        bypass_syms: set[str],
    ) -> None:
        """R4-P2-2 / R5-P2-2 guard: Before committing a permanent weight rebase, block if:
        1) A live broker quote differs from Yahoo's latest quote by a split-like ratio (>= 1.35x); OR
        2) For a real-market (`yahoo`/`shioaji_us`), non-inferred base price, our split-adjusted base price
           diverges >= 1.35x outside Yahoo's own restated historical bar `[low, high]` range on that base date!
           (Skips Paper slider overrides/snapshots; warns instead of blocking for legacy Paper ETFs with no source.)
        """
        self._check_live_vs_yahoo_price_divergence(
            [c.symbol for c in etf.constituents],
            quotes_map,
            eff_date,
            action_label="調整權重",
            bypass_syms=bypass_syms,
        )
        is_paper_etf = (etf.broker_mode in PAPER_ACCOUNT_IDS) or self._is_paper_broker()
        for c in etf.constituents:
            if c.symbol in bypass_syms:
                continue
            q = quotes_map.get(c.symbol)
            if not self._is_quote_usable_for_valuation(q) or q is None or q.is_override:
                continue
            if float(etf.base_prices.get(c.symbol) or 0.0) <= 0 or etf.base_prices_date_inferred:
                continue
            bp_src = (etf.base_prices_sources.get(c.symbol) or "").strip()
            if bp_src and bp_src not in ("yahoo", "shioaji_us", "shioaji_tw"):
                # R5-P2-2: Base price came from a Paper slider override or offline snapshot — skip real-bar check!
                continue
            sym_bp_d = self._get_etf_symbol_base_date(etf, c.symbol)
            base_bar = self.market_data.get_cached_kbar_on_or_before(c.symbol, sym_bp_d)
            if base_bar is not None and base_bar.high > 0 and base_bar.low > 0:
                adj_bp_hist, _, _ = self._get_split_adjusted_base_price_checked(
                    etf, c.symbol, required_et_date=eff_date, until_et_date=""
                )
                if adj_bp_hist > base_bar.high * 1.35 or adj_bp_hist < base_bar.low / 1.35:
                    if not bp_src and is_paper_etf:
                        # Legacy Paper ETF without recorded base_prices_sources: warn instead of permanently blocking!
                        logger.warning(
                            "Legacy Paper ETF %s constituent %s base price $%.2f differs from %s Yahoo bar $%.2f; allowing rebase",
                            etf.ticker,
                            c.symbol,
                            adj_bp_hist,
                            sym_bp_d,
                            base_bar.close,
                        )
                        continue
                    raise ValueError(
                        f"成分股 {c.symbol} 基準價與 Yahoo 歷史還原價存在拆合股級別落差"
                        f"（{sym_bp_d} 歷史收盤 {self._cur()}{base_bar.close:.2f} vs 基準 {self._cur()}{adj_bp_hist:.2f}），"
                        f"疑似 Yahoo 尚未發布拆合股事件，為避免毀損歷史淨值暫時禁止調整權重"
                    )

    def _rebase_custom_etf_nav(
        self,
        etf: CustomETF,
        quotes_map: dict[str, Quote],
        new_constituents: Optional[list[CustomETFConstituent]] = None,
        require_all_quotes: bool = False,
        allow_unverified_removal: bool = False,
    ) -> bool:
        """R2-2 / R2-3 / R3-P2-1 / R3-P3-1 / R4-P2-1 / R4-P2-2: Single shared chain-linked rebase helper.
        - Uses per-symbol quote session dates (`base_prices_dates`) so stale pre-split quotes keep their own date.
        - Blocks rebases on unverified splits OR split-like live-vs-Yahoo price divergence.
        - Allows explicit confirmed removal (`allow_unverified_removal=True`) of Yahoo-confirmed 404/delisted tickers
          using their last known price so an ETF is never permanently locked!
        """
        target_list = new_constituents if new_constituents is not None else etf.constituents
        eff_date = self._effective_base_price_et_date()
        removed_syms = {c.symbol for c in etf.constituents} - {c.symbol for c in target_list}
        not_found_removed = {
            s for s in removed_syms if self.market_data.is_symbol_not_found(s)
        }
        bypass_404_syms: set[str] = not_found_removed if allow_unverified_removal else set()

        # Verify old base-priced constituents have valuation-usable quotes AND verified split history
        missing_old = [
            c.symbol
            for c in etf.constituents
            if c.symbol not in bypass_404_syms
            and float(etf.base_prices.get(c.symbol) or 0.0) > 0
            and not self._is_quote_usable_for_valuation(quotes_map.get(c.symbol))
        ]
        missing_new = [
            c.symbol
            for c in target_list
            if not self._is_quote_usable_for_valuation(quotes_map.get(c.symbol))
        ]
        unverified_splits: list[str] = []
        for c in etf.constituents:
            if (
                c.symbol in bypass_404_syms
                or c.symbol in missing_old
                or float(etf.base_prices.get(c.symbol) or 0.0) <= 0
            ):
                continue
            sym_since = self._get_etf_symbol_base_date(etf, c.symbol)
            if self.market_data.is_symbol_not_found(c.symbol) and (
                not sym_since or sym_since < eff_date
            ):
                unverified_splits.append(c.symbol)
                continue
            q = quotes_map.get(c.symbol)
            q_et_d = (
                self._quote_effective_et_date(q, eff_date)
                if self._is_quote_usable_for_valuation(q)
                else eff_date
            )
            if not self._get_split_adjusted_base_price_checked(
                etf, c.symbol, required_et_date=eff_date, until_et_date=q_et_d
            )[2]:
                unverified_splits.append(c.symbol)

        def _format_404_removal_detail(syms_404: list[str]) -> str:
            parts: list[str] = []
            for s in syms_404:
                raw_bp = float(etf.base_prices.get(s) or 0.0)
                _p, lbl, _real = self._resolve_404_removal_price(quotes_map.get(s), raw_bp)
                parts.append(f"{s}（將依{lbl}結算移除）")
            return "、".join(parts)

        has_history = bool(etf.base_prices) or abs(float(etf.base_nav) - 100.0) > 0.001
        if require_all_quotes and (missing_old or missing_new):
            if has_history:
                bad = sorted(set(missing_old) | set(missing_new))
                nf_in_bad = [s for s in bad if s in not_found_removed]
                if nf_in_bad and len(nf_in_bad) == len(bad):
                    raise ValueError(
                        f"成分股 {_format_404_removal_detail(nf_in_bad)} 已被 Yahoo 標記為查無資料／可能下市（404）且缺乏即時報價。"
                        f"若確定移除，請勾選「確認依最後價格移除無資料成分股」後再提交"
                    )
                raise ValueError(
                    f"成分股 {', '.join(bad)} 目前缺乏即時或歷史收盤報價，為避免洗掉歷史績效暫時禁止調整權重，請待報價恢復後再修改"
                )
            # No history yet (base_nav=100, base_prices={}): safe to keep base_prices empty for unquoted syms
            new_bp: dict[str, float] = {}
            new_bpd: dict[str, str] = {}
            new_bps: dict[str, str] = {}
            for c in target_list:
                q_c = quotes_map.get(c.symbol)
                if self._is_quote_usable_for_valuation(q_c) and q_c is not None:
                    new_bp[c.symbol] = round(float(q_c.price), 4)
                    new_bpd[c.symbol] = self._quote_effective_et_date(q_c, eff_date)
                    new_bps[c.symbol] = self._classify_quote_base_source(q_c)
            etf.base_prices = new_bp
            etf.base_prices_dates = new_bpd
            etf.base_prices_sources = new_bps
            etf.base_prices_date = min(new_bpd.values()) if new_bpd else ""
            etf.base_prices_date_inferred = False
            return True
        if unverified_splits:
            if require_all_quotes or (has_history and new_constituents is not None):
                bad_sp = sorted(set(unverified_splits))
                nf_in_bad = [s for s in bad_sp if s in not_found_removed]
                if nf_in_bad and len(nf_in_bad) == len(bad_sp):
                    raise ValueError(
                        f"成分股 {_format_404_removal_detail(nf_in_bad)} 已被 Yahoo 標記為查無資料／可能下市（404），無法驗證最新拆合股狀態。"
                        f"若確定移除，請勾選「確認依最後價格移除無資料成分股」後再提交"
                    )
                raise ValueError(
                    f"成分股 {', '.join(bad_sp)} 尚未完成最新交易日拆合股驗證，為避免毀損歷史淨值暫時禁止調整權重，請待 Yahoo 行情恢復後再修改"
                )
            return False
        if missing_old or missing_new:
            return False

        if require_all_quotes or (has_history and new_constituents is not None):
            self._check_rebase_price_split_divergence(etf, quotes_map, eff_date, bypass_404_syms)

        cur_nav, _, nav_held, eval_missing_q, eval_unverified_sp = self._evaluate_etf_virtual_nav(
            etf, quotes_map, bypass_404_syms=bypass_404_syms
        )
        # Phase 11 R2 P2-A: Allow initial/partial base-price seeding when `not has_history` OR when `nav_held`
        # is SOLELY due to constituents lacking `base_prices` (all live quotes & split verifications already passed above!).
        missing_bp_only = (
            bool(eval_missing_q)
            and not eval_unverified_sp
            and all(float(etf.base_prices.get(s) or 0.0) <= 0 for s in eval_missing_q)
        )
        if nav_held and has_history and not missing_bp_only:
            if require_all_quotes or (has_history and new_constituents is not None):
                raise ValueError(
                    "目前虛擬淨值尚未通過報價與拆合股驗證，為避免毀損歷史淨值暫時禁止調整權重"
                )
            return False
        new_bp_final: dict[str, float] = {}
        new_bpd_final: dict[str, str] = {}
        new_bps_final: dict[str, str] = {}
        for c in target_list:
            q_c = quotes_map[c.symbol]
            new_bp_final[c.symbol] = round(float(q_c.price), 4)
            new_bpd_final[c.symbol] = self._quote_effective_et_date(q_c, eff_date)
            new_bps_final[c.symbol] = self._classify_quote_base_source(q_c)
        etf.base_nav = cur_nav
        etf.base_prices = new_bp_final
        etf.base_prices_dates = new_bpd_final
        etf.base_prices_sources = new_bps_final
        etf.base_prices_date = min(new_bpd_final.values()) if new_bpd_final else eff_date
        etf.base_prices_date_inferred = False
        return True

    def _resolve_valuation_quote(
        self, symbol: str, fetched_quote: Quote
    ) -> tuple[Optional[Quote], bool]:
        """R2 P2-3: Unified valuation quote selector shared with `AccountManager._estimate_account_valuation`
        so live `/api/dashboard`, non-live `/api/dashboard`, and `/api/accounts` ALWAYS compute the
        exact same holding price and `valuation_stale` flag (both during RTH and off-hours)!
        """
        if self._is_paper_broker():
            return fetched_quote, False
        cached_q, cached_age = self.broker.get_cached_quote_with_age(symbol)
        if cached_q is not None and self._is_quote_usable_for_valuation(cached_q):
            return cached_q, is_quote_valuation_stale(cached_q, cached_age)
        if fetched_quote is not None and self._is_quote_usable_for_valuation(fetched_quote):
            return fetched_quote, is_quote_valuation_stale(fetched_quote, 0.0)
        return None, False

    def _collect_subscription_symbols(
        self,
        *,
        bots: Optional[list[BotConfig]] = None,
        resting: Optional[list[QueuedCompensationOrder]] = None,
        manual: Optional[list[ManualPosition]] = None,
        custom_etfs: Optional[list[CustomETF]] = None,
    ) -> tuple[list[str], list[str]]:
        """P2-2: Unified subscription symbol set shared by BOTH `evaluate_all_bots` AND
        `refresh_held_valuation_quotes_unlocked` so background valuation refreshes NEVER unsubscribe
        bot-watched or resting-compensation symbols!
        Returns `(all_sub_symbols, priority_symbols)`.
        """
        if bots is None or manual is None or custom_etfs is None:
            _, b_all, _, m_all, _, e_all, _ = self.db.get_portfolio_valuation_snapshot(
                fail_on_corrupt_bot_or_manual=False
            )
            bots = b_all if bots is None else bots
            manual = m_all if manual is None else manual
            custom_etfs = e_all if custom_etfs is None else custom_etfs
        if resting is None:
            resting = (
                self.db.list_compensation_orders(status="resting_limit")
                + self.db.list_compensation_orders(status="queued")
                + self.db.list_compensation_orders(status="processing")
            )

        etfs_by_id = {e.id: e for e in custom_etfs}
        active_bot_syms = {
            s
            for b in bots
            if (not b.is_paused and b.status != "paused")
            or b.pause_reason == "auto_reject_cooldown"
            for s in self._bot_market_symbols(b, etfs_by_id)
        }
        resting_syms = {c.symbol for c in resting}
        open_order_syms = {o.symbol for o in self.db.list_open_orders()}
        priority_set = active_bot_syms | resting_syms | open_order_syms
        held_set = (
            {s for b in bots if b.total_shares > 0 for s in self._bot_market_symbols(b, {})}
            | {mp.symbol for mp in manual if mp.shares > 0}
            | {c.symbol for etf_i in custom_etfs for c in etf_i.constituents if c.shares > 0}
        )
        # Phase 11: Also passively subscribe unheld Custom ETF constituents as lower-priority
        # contracts within the 150-contract cap so live terminal NAV ticks stay fresh at 0 API cost!
        etf_watch_set = {c.symbol for etf_i in custom_etfs for c in etf_i.constituents}
        all_set = priority_set | held_set | etf_watch_set
        return sorted(all_set), sorted(priority_set | held_set)

    def refresh_held_valuation_quotes_unlocked(self, force: bool = False) -> list[str]:
        """R2 P2-2: Lock-free background valuation refresh for ALL held non-paper symbols
        (manual positions, custom ETFs, paused bots with shares) + USD/TWD FX rate.
        Runs COMPLETELY OUTSIDE `_engine_lock` so slow/unreachable Yahoo calls NEVER delay
        live order sync, trailing take-profit, or trading mutations!
        """
        if self._is_paper_broker():
            return []
        now_val_m = time.monotonic()
        if (
            not force
            and self._last_held_valuation_refresh_mono > 0.0
            and (now_val_m - self._last_held_valuation_refresh_mono) < 60.0
        ):
            return []
        self._last_held_valuation_refresh_mono = now_val_m

        _, bots_v, _, manual_v, _, etfs_v, _ = self.db.get_portfolio_valuation_snapshot(
            fail_on_corrupt_bot_or_manual=False
        )
        held_syms = sorted(
            {s for b in bots_v if b.total_shares > 0 for s in self._bot_market_symbols(b, {})}
            | {mp.symbol for mp in manual_v if mp.shares > 0}
            | {
                c.symbol
                for etf_v in etfs_v
                for c in etf_v.constituents
                if c.shares > 0
            }
        )
        if held_syms:
            try:
                if self.broker.is_healthy():
                    # P2-2: ALWAYS sync the unified symbol set (active bots + resting comps + held)
                    # so this background refresh NEVER unsubscribes watched-but-unheld bot symbols!
                    all_sub_syms, prio_sub_syms = self._collect_subscription_symbols(
                        bots=bots_v, manual=manual_v, custom_etfs=etfs_v
                    )
                    if all_sub_syms:
                        self.broker.sync_subscriptions(all_sub_syms, priority_symbols=prio_sub_syms)
            except Exception:
                logger.debug("Background broker subscription sync skipped for %s", held_syms)
            try:
                self.broker.prefetch_quotes(held_syms)
            except Exception:
                logger.debug("Background broker valuation prefetch skipped for %s", held_syms)
            missing_for_yahoo: list[str] = []
            for h_sym in held_syms:
                q_h, age_h = self.broker.get_cached_quote_with_age(h_sym)
                if (
                    q_h is None
                    or not self._is_quote_usable_for_valuation(q_h)
                    or (age_h is not None and age_h >= 60.0)
                ):
                    missing_for_yahoo.append(h_sym)
            if missing_for_yahoo:
                try:
                    self.market_data.prefetch_quotes(missing_for_yahoo, budget_sec=3.0)
                except Exception:
                    logger.debug("Background Yahoo valuation prefetch skipped for %s", missing_for_yahoo)
        try:
            self.market_data.get_usd_twd_rate()
        except Exception:
            logger.debug("Background live FX refresh skipped")
        return held_syms

    def _enrich_custom_etf(
        self, etf: CustomETF, quotes_map: Optional[dict[str, Quote]] = None
    ) -> dict[str, Any]:
        open_etf_orders = self._get_etf_reserved_orders(etf.id)
        open_by_sym: dict[str, int] = {}
        for o in open_etf_orders:
            open_by_sym[o.symbol.upper()] = open_by_sym.get(o.symbol.upper(), 0) + 1

        total_mv = 0.0
        total_cost = 0.0
        total_shares = 0
        weighted_day_chg = 0.0
        constituent_rows: list[dict[str, Any]] = []
        resolved_quotes: dict[str, Quote] = {}
        used_cost_fallback = False
        valuation_stale = False
        oldest_as_of: Optional[str] = None

        for c in etf.constituents:
            q = quotes_map[c.symbol] if (quotes_map and c.symbol in quotes_map) else self.broker.get_quote(c.symbol)
            resolved_quotes[c.symbol] = q
            cost_val = round(c.total_cost_basis, 2) if c.shares > 0 else 0.0
            val_q, val_is_stale = self._resolve_valuation_quote(c.symbol, q)
            no_live_quote = (not self._is_paper_broker()) and val_q is None
            disp_q = val_q if (c.shares > 0 and val_q is not None) else q
            if c.shares > 0 and no_live_quote:
                mv = cost_val if cost_val > 0 else round(c.shares * c.avg_cost, 2)
                used_cost_fallback = True
            else:
                eff_q = val_q if val_q is not None else q
                mv = round(c.shares * eff_q.price, 2)
                if c.shares > 0 and not self._is_paper_broker():
                    if val_is_stale:
                        valuation_stale = True
                    ts_q = str(getattr(eff_q, "timestamp", "") or "").strip()
                    if ts_q and (oldest_as_of is None or ts_q < oldest_as_of):
                        oldest_as_of = ts_q
            unrealized = round(mv - cost_val, 2) if c.shares > 0 else 0.0
            unrealized_pct = round((unrealized / cost_val) * 100.0, 2) if cost_val > 0 else 0.0
            total_mv += mv
            total_cost += cost_val
            total_shares += c.shares
            if not no_live_quote:
                weighted_day_chg += (c.target_weight_pct / 100.0) * float(disp_q.change_pct or 0.0)

            constituent_rows.append(
                {
                    **c.model_dump(),
                    "current_price": None if no_live_quote else disp_q.price,
                    "change_pct": None if no_live_quote else disp_q.change_pct,
                    "quote_unavailable": no_live_quote,
                    "is_stale": True if no_live_quote else (val_is_stale if (c.shares > 0 and val_q is not None) else q.is_stale),
                    "is_simulated_override": False if no_live_quote else disp_q.is_override,
                    "market_value_usd": mv,
                    "unrealized_pnl_usd": unrealized,
                    "unrealized_pnl_pct": unrealized_pct,
                    "free_sell_shares": self._get_free_etf_sell_shares(etf, c.symbol),
                    "open_orders_count": open_by_sym.get(c.symbol, 0),
                }
            )

        total_mv = round(total_mv, 2)
        total_cost = round(total_cost, 2)
        total_unrealized = round(total_mv - total_cost, 2) if total_shares > 0 else 0.0
        total_unrealized_pct = round((total_unrealized / total_cost) * 100.0, 2) if total_cost > 0 else 0.0
        virtual_nav, nav_return_pct, nav_held, missing_q_syms, unverified_sp_syms = (
            self._evaluate_etf_virtual_nav(etf, resolved_quotes)
        )
        if unverified_sp_syms and self.market_data.enable_live_yahoo:
            self.market_data.schedule_background_split_sync(
                unverified_sp_syms, self._effective_base_price_et_date(), need_quote_cache=True
            )
        nav_unverified_reason = ""
        if unverified_sp_syms:
            nav_unverified_reason = (
                f"成分股 {', '.join(sorted(set(unverified_sp_syms)))} 尚未完成最新交易日拆合股驗證，淨值暫維持上次基準"
            )
        elif missing_q_syms:
            missing_live_syms = [
                s for s in missing_q_syms if float(etf.base_prices.get(s) or 0.0) > 0
            ]
            if missing_live_syms:
                nav_unverified_reason = (
                    f"成分股 {', '.join(sorted(set(missing_live_syms)))} 缺乏即時或歷史報價，淨值暫維持上次基準"
                )
            else:
                nav_unverified_reason = (
                    f"成分股 {', '.join(sorted(set(missing_q_syms)))} 尚未建立基準價，待行情完整後將自動補齊基準"
                )

        max_abs_drift = 0.0
        for row in constituent_rows:
            actual_w = round((row["market_value_usd"] / total_mv) * 100.0, 2) if total_mv > 0 else 0.0
            drift = round(actual_w - float(row["target_weight_pct"]), 2) if total_mv > 0 else 0.0
            row["actual_weight_pct"] = actual_w
            row["drift_pct"] = drift
            if total_mv > 0:
                max_abs_drift = max(max_abs_drift, abs(drift))

        needs_review_cnt = sum(
            1 for o in open_etf_orders if o.status in ("pending_submit", "unknown", "needs_review")
        )
        queued_comps_cnt = len(self._get_etf_active_compensations(etf.id))
        out = etf.model_dump()
        out["constituents"] = constituent_rows
        out["virtual_nav"] = virtual_nav
        out["nav_return_pct"] = nav_return_pct
        out["nav_verified"] = not nav_held
        out["nav_unverified_reason"] = nav_unverified_reason
        out["day_change_pct"] = round(weighted_day_chg, 2)
        out["total_shares"] = total_shares
        out["market_value_usd"] = total_mv
        out["total_market_value_usd"] = total_mv
        out["total_cost_basis_usd"] = total_cost
        out["unrealized_pnl_usd"] = total_unrealized
        out["unrealized_pnl_pct"] = total_unrealized_pct
        out["max_abs_drift_pct"] = round(max_abs_drift, 2)
        out["open_orders_count"] = len(open_etf_orders)
        out.update(self._etf_order_flags(etf.id, open_etf_orders))
        out["needs_review_count"] = needs_review_cnt
        out["queued_comps_count"] = queued_comps_cnt
        out["valuation_uses_cost_fallback"] = used_cost_fallback
        out["valuation_stale"] = valuation_stale
        out["valuation_as_of"] = oldest_as_of
        return out

    def list_custom_etfs(self) -> list[dict[str, Any]]:
        etfs, corrupt_etfs = self.db.list_custom_etfs_safe()
        if corrupt_etfs:
            self._report_corrupt_custom_etfs(corrupt_etfs)
        all_syms = list({c.symbol for e in etfs for c in e.constituents})
        if all_syms:
            self.broker.prefetch_quotes(all_syms)
        return [self._enrich_custom_etf(e) for e in etfs]

    @staticmethod
    def _compute_sma_points(
        bars: list[KBar], period: int, min_time: str = ""
    ) -> list[dict[str, Any]]:
        """Compute simple moving average over full history BEFORE display slicing so even 1M charts have full MA60."""
        if period <= 0 or len(bars) < period:
            return []
        out: list[dict[str, Any]] = []
        running = 0.0
        for idx, b in enumerate(bars):
            running += float(b.close)
            if idx >= period:
                running -= float(bars[idx - period].close)
            if idx >= period - 1:
                if not min_time or b.time >= min_time:
                    out.append({"time": b.time, "value": round(running / period, 2)})
        return out

    @staticmethod
    def _is_fresh_rth_quote(
        q: Optional[Quote],
        today_et: str,
        *,
        now_utc: Optional[datetime] = None,
        max_age_sec: float = 900.0,
        market: MarketType = "US",
    ) -> bool:
        """Phase 6 R2 P3-2: Verify a live quote is genuinely from today's RTH session:
        - Timestamp date in market TZ (`America/New_York` or `Asia/Taipei`) equals `today_et`
        - Timestamp time is >= 09:30 ET (US) or >= 09:00 TW (TW)
        - Quote age relative to `_utc_now()` is <= `max_age_sec` (15m max, tolerating minor clock skew).
        """
        if q is None or not q.timestamp:
            return False
        try:
            from datetime import time as dtime

            mkt_tz = TW_TZ if market == "TW" else ET_TZ
            open_cut = dtime(9, 0) if market == "TW" else dtime(9, 30)
            dt = datetime.fromisoformat(q.timestamp)
            if dt.tzinfo is None:
                dt = dt.replace(tzinfo=timezone.utc)
            dt_local = dt.astimezone(mkt_tz)
            if dt_local.date().isoformat() != today_et:
                return False
            if dt_local.time() < open_cut:
                return False
            ref_utc = now_utc or _utc_now()
            if ref_utc.tzinfo is None:
                ref_utc = ref_utc.replace(tzinfo=timezone.utc)
            age = (ref_utc - dt.astimezone(timezone.utc)).total_seconds()
            if age > max_age_sec or age < -300.0:
                return False
            return True
        except Exception:
            return False

    def stitch_live_quote_into_kbars(
        self,
        raw_bars: list[KBar],
        quote: Optional[Quote],
        session: MarketSessionInfo,
        *,
        now_utc: Optional[datetime] = None,
    ) -> list[KBar]:
        """Phase 6 R2 P3-3: Single shared bar sanitization & session-safe live/override stitching helper
        used by BOTH composite Custom ETF K-lines AND single-symbol `/api/market/kbars/{symbol}`!
        """
        dedup: dict[str, KBar] = {}
        for b in raw_bars or []:
            t = str(b.time or "").strip()
            if not t:
                continue
            try:
                o, h, l, c = float(b.open), float(b.high), float(b.low), float(b.close)
                v = max(int(b.volume or 0), 0)
            except Exception:
                continue
            if not all(math.isfinite(x) and x > 0 for x in (o, h, l, c)):
                continue
            dedup[t] = KBar(
                time=t,
                open=o,
                high=max(h, o, c),
                low=min(l, o, c),
                close=c,
                volume=v,
            )
        sorted_bars = [dedup[k] for k in sorted(dedup.keys())]
        if not sorted_bars or quote is None or not (math.isfinite(quote.price) and quote.price > 0):
            return sorted_bars

        today_et = session.et_date_str
        last = sorted_bars[-1]
        qp = round(float(quote.price), 2)
        if quote.is_override:
            if last.time == today_et:
                sorted_bars[-1] = KBar(
                    time=last.time,
                    open=last.open,
                    high=max(last.high, qp),
                    low=min(last.low, qp),
                    close=qp,
                    volume=last.volume,
                )
            elif last.time < today_et and session.is_rth:
                sorted_bars.append(
                    KBar(
                        time=today_et,
                        open=last.close,
                        high=max(last.close, qp),
                        low=min(last.close, qp),
                        close=qp,
                        volume=0,
                    )
                )
            else:
                sorted_bars[-1] = KBar(
                    time=last.time,
                    open=last.open,
                    high=max(last.high, qp),
                    low=min(last.low, qp),
                    close=qp,
                    volume=last.volume,
                )
        elif (
            session.is_rth
            and not quote.is_stale
            and quote.source != "snapshot"
            and self._is_fresh_rth_quote(quote, today_et, now_utc=now_utc, market=self.market)
        ):
            if last.time == today_et:
                sorted_bars[-1] = KBar(
                    time=last.time,
                    open=last.open,
                    high=max(last.high, qp),
                    low=min(last.low, qp),
                    close=qp,
                    volume=last.volume,
                )
            elif last.time < today_et:
                sorted_bars.append(
                    KBar(
                        time=today_et,
                        open=last.close,
                        high=max(last.close, qp),
                        low=min(last.close, qp),
                        close=qp,
                        volume=0,
                    )
                )
        return sorted_bars

    def get_symbol_kbars_with_source(
        self, symbol: str, days: int = 120
    ) -> tuple[Quote, list[KBar], str]:
        """Phase 6 R2 P1-1 / P3-3: Unified single-symbol K-line loader sharing live RTH/override stitching
        with Custom ETFs and returning authoritative `data_source`!
        """
        quote, bars, data_source, _meta = self._load_symbol_kbars(symbol, days=days)
        return quote, bars, data_source

    def _load_symbol_kbars(
        self, symbol: str, days: int = 120, *, range_key: Optional[str] = None
    ) -> tuple[Quote, list[KBar], str, dict[str, Any]]:
        """Shared loader: legacy `days` (bar count, <=450 -> fresh recent Yahoo window) or long-range `range_key`
        (`3y`/`5y`/`10y`/`max`/...) served by the persistent free-history cache. The quote used to stitch today's
        bar is the browse quote (streaming cache first; free sources otherwise — ZERO broker snapshots)."""
        sym = symbol.upper().strip()
        allow_sim = self._is_paper_broker()
        eff_check_d = self._effective_base_price_et_date()
        meta: dict[str, Any] = {"range": (range_key or "").lower() or None, "history_source": "", "cache_hit": False}
        start_date: Optional[str] = None
        use_long = False
        if range_key:
            today_mkt = datetime.now(TW_TZ if self.market == "TW" else ET_TZ).date()
            start_date = range_key_to_start_date(range_key, today_mkt)
            use_long = start_date is None or start_date < (today_mkt - timedelta(days=600)).isoformat()
            days_clamped = 10_000
        else:
            days_clamped = max(1, min(int(days), 10_000))
            use_long = days_clamped > 450

        raw_bars: list[KBar] = []
        data_source = "unavailable"
        if use_long:
            raw_bars, data_source, h_meta = self.market_data.get_history_kbars_with_source(
                sym,
                start_date=start_date,
                min_bars=0 if range_key else days_clamped,
                check_et_date=eff_check_d,
            )
            meta.update(h_meta)
            if not raw_bars and allow_sim:
                n_sim = days_clamped if not range_key else 1250
                raw_bars = self.market_data.get_simulated_kbars_direct(sym, min(n_sim, 2500), apply_override=False)
                data_source = "simulated" if raw_bars else "unavailable"
        else:
            fetch_n = days_clamped
            if start_date:
                fetch_n = 450
            raw_bars, data_source = self.broker.get_kbars_with_source(
                sym,
                fetch_n,
                allow_synthetic_fallback=allow_sim,
                apply_override=False,
                check_et_date=eff_check_d,
            )
            meta["history_source"] = data_source
        # R3-P3-3 & R4-P3-2: If K-bar fetch fell back OR Yahoo is currently in per-symbol / circuit-breaker
        # cooldown (e.g. Yahoo failed after returning usable <24h cached bars!), read cached/fallback quote
        # with ZERO network I/O on Paper or unhealthy brokers so we NEVER contact Yahoo twice during an outage!
        if (
            data_source in ("simulated", "unavailable")
            or self.market_data.is_yahoo_in_cooldown(sym)
        ) and (isinstance(self.broker, PaperBroker) or not self.broker.is_healthy()):
            quote = self.market_data.get_cached_or_fallback_quote(sym)
        else:
            quote = self._get_browse_quote(sym)
        if not raw_bars:
            return quote, [], "unavailable", meta
        stitched = self.stitch_live_quote_into_kbars(
            raw_bars, quote, self.get_market_session()
        )
        if start_date:
            sliced = [b for b in stitched if b.time >= start_date]
            stitched = sliced if len(sliced) >= 2 else stitched[-2:]
        else:
            stitched = stitched[-days_clamped:]
        return quote, stitched, data_source, meta

    def get_symbol_kbars_payload(
        self, symbol: str, days: int = 120, *, range_key: Optional[str] = None
    ) -> dict[str, Any]:
        """API payload for `/api/market/kbars/{symbol}` incl. transparent history metadata for the chart badge."""
        sym = symbol.upper().strip()
        quote, bars, data_source, meta = self._load_symbol_kbars(sym, days=days, range_key=range_key)
        live_src = quote.source if quote is not None else ""
        stitched_live = bool(
            bars
            and quote is not None
            and not quote.is_stale
            and live_src in ("shioaji_us", "shioaji_tw", "yahoo", "twse_mis", "simulated_tick")
            and abs(bars[-1].close - round(float(quote.price), 2)) < 1e-6
        )
        return {
            "symbol": sym,
            "quote": quote.model_dump(),
            "bars": [b.model_dump() for b in bars],
            "data_source": data_source,
            "history": {
                "range": meta.get("range"),
                "history_source": meta.get("history_source") or data_source,
                "cache_hit": bool(meta.get("cache_hit")),
                "start_date": bars[0].time if bars else None,
                "end_date": bars[-1].time if bars else None,
                "bar_count": len(bars),
                "live_source": live_src,
                "live_stitched": stitched_live,
            },
        }

    def _fetch_etf_constituent_kbars(
        self,
        symbols: list[str],
        fetch_days: int,
        *,
        timeout_sec: float = 6.5,
        use_long_history: bool = False,
        history_start: Optional[str] = None,
    ) -> tuple[dict[str, list[KBar]], dict[str, str], str]:
        """Lock-free bounded parallel constituent K-bar fetch for Custom ETFs & preset themes (Phase 6 P2-6 / R2-P2-1).
        - Pass 1 ALWAYS requests real market history (`allow_synthetic_fallback=False, apply_override=False`)
          under a bounded timeout (even for 1 symbol!). On timeout, reads `<24h` cached real Yahoo bars
          with ZERO network I/O so slow refreshes never discard valid cached history!
        - Pass 2 (Paper mode ONLY): if ZERO constituents have real bars, generates deterministic simulated
          bars via `get_simulated_kbars_direct()` with ZERO network calls (`no_network=True`), NEVER mixing
          real Yahoo bars with simulated bars!
        - Non-paper modes (Live/Sim/IBKR) NEVER fabricate simulated bars (`data_source='unavailable'`).
        """
        dedup_syms: list[str] = []
        seen: set[str] = set()
        for raw in symbols:
            s = raw.upper().strip()
            if s and s not in seen:
                seen.add(s)
                dedup_syms.append(s)
        if not dedup_syms:
            return {}, {}, "unavailable"

        eff_check_d = self._effective_base_price_et_date()

        def _fetch_one_real(sym: str) -> tuple[list[KBar], str]:
            try:
                if use_long_history:
                    # Long-range (3Y/5Y/10Y/max): free persistent history cache, ZERO broker traffic
                    lb, ls, _m = self.market_data.get_history_kbars_with_source(
                        sym, start_date=history_start, check_et_date=eff_check_d
                    )
                    return lb, ls
                return self.broker.get_kbars_with_source(
                    sym,
                    fetch_days,
                    allow_synthetic_fallback=False,
                    apply_override=False,
                    check_et_date=eff_check_d,
                )
            except Exception:
                logger.warning("Failed fetching constituent kbars for %s", sym)
                return [], "unavailable"

        bars_by_sym: dict[str, list[KBar]] = {}
        src_by_sym: dict[str, str] = {}

        ex = ThreadPoolExecutor(
            max_workers=min(6, len(dedup_syms)), thread_name_prefix="etf-kbars"
        )
        try:
            fut_map = {ex.submit(_fetch_one_real, sym): sym for sym in dedup_syms}
            done, _pending = cf_wait(fut_map.keys(), timeout=max(float(timeout_sec), 0.05))
            for fut, sym in fut_map.items():
                if fut in done:
                    try:
                        b, s = fut.result()
                    except Exception:
                        b, s = [], "unavailable"
                else:
                    # P2-6: On timeout, fall back to zero-network `<24h` real cache instead of discarding!
                    b, s = self.market_data.get_cached_kbars_no_network(
                        sym, fetch_days, apply_override=False
                    )
                bars_by_sym[sym] = b
                src_by_sym[sym] = s
        finally:
            ex.shutdown(wait=False)

        real_sources = {s for s in src_by_sym.values() if s not in ("unavailable", "simulated")}
        has_any_real = any(
            bool(bars_by_sym.get(sym)) and src_by_sym.get(sym) not in ("unavailable", "simulated")
            for sym in dedup_syms
        )
        if has_any_real:
            overall = "yahoo" if "yahoo" in real_sources else (next(iter(real_sources), "broker"))
            return bars_by_sym, src_by_sym, overall

        # R2-P2-1: Paper mode ONLY fallback when ZERO real bars exist -> truly ZERO network I/O!
        if self._is_paper_broker():
            for sym in dedup_syms:
                b = self.market_data.get_simulated_kbars_direct(
                    sym, min(fetch_days, 2500), apply_override=False
                )
                bars_by_sym[sym] = b
                src_by_sym[sym] = "simulated" if b else "unavailable"
            if any(bars_by_sym.values()):
                return bars_by_sym, src_by_sym, "simulated"

        return bars_by_sym, src_by_sym, "unavailable"

    def _build_synthetic_etf_kbars(
        self,
        *,
        constituent_specs: list[tuple[str, float]],
        bars_by_sym: dict[str, list[KBar]],
        live_quotes_by_sym: dict[str, Quote],
        days: int,
        base_prices: Optional[dict[str, float]],
        base_nav: float,
        cost_basis_nav: Optional[float],
        data_source: str,
        nav_held: bool = False,
        base_prices_date: str = "",
        base_prices_dates: Optional[dict[str, str]] = None,
        base_prices_sources: Optional[dict[str, str]] = None,
        base_prices_date_inferred: bool = False,
        unverified_split_syms: Optional[list[str]] = None,
        extra_warnings: Optional[list[str]] = None,
        display_start: Optional[str] = None,
    ) -> dict[str, Any]:
        """Compute weighted synthetic buy-and-hold OHLCV K-bars + MA5/MA20/MA60 + period risk stats.

        `display_start` (calendar `YYYY-MM-DD`, long-range charts) displays bars on/after that date; constituents
        listed later (recent IPOs) clamp the series to the COMMON valid range — never zero-filled.
        """
        warnings: list[str] = list(extra_warnings or [])
        missing_symbols: list[str] = []
        session = self.get_market_session()

        if nav_held:
            cost_basis_nav = None
            if unverified_split_syms:
                warnings.append(
                    f"成分股 {', '.join(sorted(set(unverified_split_syms)))} 尚未完成最新交易日拆合股驗證，目前虛擬淨值標記為未驗證且暫隱藏持倉成本參考線"
                )
            else:
                warnings.append("部分成分股即時報價暫時中斷，持倉成本參考線暫隱藏；歷史 K 線仍依已取得之真實日 K 繪製")

        # 1) Sanitize, deduplicate, sort & stitch live RTH / override via shared helper (R2 P3-2 / P3-3)
        clean_by_sym: dict[str, list[KBar]] = {}
        weight_by_sym: dict[str, float] = {}
        for raw_sym, raw_w in constituent_specs:
            sym = raw_sym.upper().strip()
            w = float(raw_w or 0.0)
            if not sym or w <= 0:
                continue
            weight_by_sym[sym] = w
            sorted_bars = self.stitch_live_quote_into_kbars(
                bars_by_sym.get(sym) or [],
                live_quotes_by_sym.get(sym),
                session,
            )
            if len(sorted_bars) < 2:
                missing_symbols.append(sym)
            else:
                clean_by_sym[sym] = sorted_bars

        if not clean_by_sym:
            warnings.append("目前無法取得任何成分股歷史 K 線資料，請稍後點擊重新載入")
            return {
                "data_source": "unavailable",
                "bars": [],
                "ma5": [],
                "ma20": [],
                "ma60": [],
                "included_symbols": [],
                "missing_symbols": missing_symbols,
                "coverage_weight_pct": 0.0,
                "nav_anchored": False,
                "uses_base_prices": False,
                "base_nav": round(base_nav, 2),
                "cost_basis_nav": cost_basis_nav,
                "high_52w": 0.0,
                "low_52w": 0.0,
                "drawdown_pct": 0.0,
                "stats": None,
                "warnings": warnings,
            }

        # 2) Compute common overlap start_date (avoid artificial step cliff from recent IPOs/spinoffs)
        def _common_dates(sym_map: dict[str, list[KBar]]) -> tuple[str, list[str]]:
            s_date = max(b[0].time for b in sym_map.values())
            u_dates = sorted({bar.time for blist in sym_map.values() for bar in blist if bar.time >= s_date})
            return s_date, u_dates

        start_date, common_dates = _common_dates(clean_by_sym)
        while len(common_dates) < 2 and len(clean_by_sym) > 1:
            outlier_sym = max(clean_by_sym.keys(), key=lambda s: clean_by_sym[s][0].time)
            clean_by_sym.pop(outlier_sym, None)
            if outlier_sym not in missing_symbols:
                missing_symbols.append(outlier_sym)
            start_date, common_dates = _common_dates(clean_by_sym)

        if len(common_dates) < 2:
            warnings.append("成分股歷史交易日重疊不足，無法合成 K 線")
            return {
                "data_source": "unavailable",
                "bars": [],
                "ma5": [],
                "ma20": [],
                "ma60": [],
                "included_symbols": [],
                "missing_symbols": missing_symbols,
                "coverage_weight_pct": 0.0,
                "nav_anchored": False,
                "uses_base_prices": False,
                "base_nav": round(base_nav, 2),
                "cost_basis_nav": cost_basis_nav,
                "high_52w": 0.0,
                "low_52w": 0.0,
                "drawdown_pct": 0.0,
                "stats": None,
                "warnings": warnings,
            }

        earliest_any = min(b[0].time for b in clean_by_sym.values())
        if display_start:
            limited_by_listing = start_date > display_start and earliest_any < start_date
        else:
            limited_by_listing = len(common_dates) < days and earliest_any < start_date
        if limited_by_listing:
            limiting_syms = [s for s, blist in clean_by_sym.items() if blist[0].time == start_date]
            warnings.append(
                f"受成分股 {', '.join(limiting_syms)} 歷史起始日（{start_date}）限制，共對齊 {len(common_dates)} 根日 K"
            )

        included_symbols = [s for s, _ in constituent_specs if s.upper().strip() in clean_by_sym]
        covered_raw_weight = sum(weight_by_sym[s] for s in included_symbols)
        if covered_raw_weight <= 0:
            covered_raw_weight = float(len(included_symbols))
        norm_weights = {s: weight_by_sym[s] / covered_raw_weight for s in included_symbols}

        if missing_symbols:
            warnings.append(
                f"成分股 {', '.join(missing_symbols)} 暫無歷史 K 線，已依其餘 {len(included_symbols)} 檔（佔原權重 {covered_raw_weight:.1f}%）正規化合成"
            )
        if data_source == "simulated":
            warnings.append("目前處於離線模擬行情，顯示為模擬盤確定性合成 K 線（非 Yahoo 歷史報價）")

        # 3) Forward-fill constituent bars onto `common_dates`
        aligned_by_sym: dict[str, list[KBar]] = {}
        for sym in included_symbols:
            by_date = {b.time: b for b in clean_by_sym[sym]}
            prior = [b for b in clean_by_sym[sym] if b.time <= start_date]
            prev_bar = prior[-1]
            series: list[KBar] = []
            for d in common_dates:
                bar = by_date.get(d)
                if bar is not None:
                    series.append(bar)
                    prev_bar = bar
                else:
                    c_fill = prev_bar.close
                    series.append(
                        KBar(time=d, open=c_fill, high=c_fill, low=c_fill, close=c_fill, volume=0)
                    )
            aligned_by_sym[sym] = series

        # 4) Exact fixed-share weighting (P2-1 / R2-P2-3 / P3-1 — ZERO arbitrary post-rescaling!)
        display_idx0 = max(len(common_dates) - days, 0)
        if display_start:
            display_idx0 = next(
                (i for i, d in enumerate(common_dates) if d >= display_start), len(common_dates) - 1
            )
            display_idx0 = min(display_idx0, max(len(common_dates) - 2, 0))
        has_all_base_prices = bool(
            base_prices
            and all(
                float(base_prices.get(sym) or 0.0) > 0
                and math.isfinite(float(base_prices.get(sym) or 0.0))
                for sym in included_symbols
            )
        )
        init_shares: dict[str, float] = {}
        if has_all_base_prices and base_prices is not None:
            eff_base_nav = float(base_nav) if base_nav > 0 else 100.0
            unexplained_split_syms: list[str] = []
            mismatch_thresh = 0.25 if base_prices_date_inferred else 0.35
            for sym in included_symbols:
                adj_bp = float(base_prices[sym])
                init_shares[sym] = (eff_base_nav * norm_weights[sym]) / adj_bp
                # R2-P2-3 / R3-P2-2 / R4-P2-2 / R5-P2-2: Check `adj_bp` against Yahoo bar only for real-market base prices!
                sym_bp_src = (base_prices_sources.get(sym) if base_prices_sources else None) or ""
                sym_bp_date = (
                    (base_prices_dates.get(sym) if base_prices_dates else None)
                    or base_prices_date
                    or ""
                ).strip()
                if (
                    sym_bp_date
                    and data_source == "yahoo"
                    and (not sym_bp_src or sym_bp_src in ("yahoo", "shioaji_us", "shioaji_tw"))
                ):
                    base_bar = next((b for b in clean_by_sym[sym] if b.time == sym_bp_date), None)
                    if base_bar is None:
                        prior_bars = [b for b in clean_by_sym[sym] if b.time <= sym_bp_date]
                        if prior_bars:
                            cand = prior_bars[-1]
                            try:
                                from datetime import date as _date

                                gap_days = (_date.fromisoformat(sym_bp_date) - _date.fromisoformat(cand.time)).days
                                if 0 <= gap_days <= 7:
                                    base_bar = cand
                            except Exception:
                                pass
                    if base_bar is not None and base_bar.close > 0:
                        ratio_err = abs((adj_bp / base_bar.close) - 1.0)
                        if ratio_err > mismatch_thresh:
                            unexplained_split_syms.append(sym)
            if unexplained_split_syms:
                if base_prices_date_inferred:
                    warnings.append(
                        f"舊版 ETF 基準日期係由先前更新時間推估，成分股 {', '.join(unexplained_split_syms)} 的基準價與該日還原收盤價差異較大（可能涉及拆合股或曾於填單前更新），建議調整權重以重校基準價"
                    )
                else:
                    warnings.append(
                        f"成分股 {', '.join(unexplained_split_syms)} 的基準價與歷史還原價差異較大（可能涉及拆合股），建議重新整理或調整權重以重校基準價"
                    )
            uses_base_prices = True
            nav_anchored = not nav_held
        else:
            for sym in included_symbols:
                disp0_bar = aligned_by_sym[sym][display_idx0]
                disp0_px = disp0_bar.open if disp0_bar.open > 0 else disp0_bar.close
                init_shares[sym] = (100.0 * norm_weights[sym]) / disp0_px
            uses_base_prices = False
            nav_anchored = False

        full_bars: list[KBar] = []
        for idx, d in enumerate(common_dates):
            o_sum = 0.0
            h_sum = 0.0
            l_sum = 0.0
            c_sum = 0.0
            vol_usd = 0.0
            for sym in included_symbols:
                b = aligned_by_sym[sym][idx]
                q_s = init_shares[sym]
                o_sum += q_s * b.open
                h_sum += q_s * b.high
                l_sum += q_s * b.low
                c_sum += q_s * b.close
                vol_usd += norm_weights[sym] * float(max(b.volume, 0)) * b.close
            so = round(o_sum, 2)
            sc = round(c_sum, 2)
            sh = max(round(h_sum, 2), so, sc)
            sl = min(round(l_sum, 2), so, sc)
            full_bars.append(KBar(time=d, open=so, high=sh, low=sl, close=sc, volume=int(round(vol_usd))))

        display_bars = full_bars[display_idx0:] if display_start else full_bars[-days:]
        disp_first_time = display_bars[0].time
        ma5 = self._compute_sma_points(full_bars, 5, min_time=disp_first_time)
        ma20 = self._compute_sma_points(full_bars, 20, min_time=disp_first_time)
        ma60 = self._compute_sma_points(full_bars, 60, min_time=disp_first_time)

        # Phase 11 P2-3: Compute full 52W (252 trading bars) high/low/drawdown ONLY when the K-line
        # series is on the exact `virtual_nav` scale (`uses_base_prices=True`), has 100% constituent
        # coverage (`missing_symbols == []`), and NAV is verified (`not nav_held`)!
        if uses_base_prices and not missing_symbols and covered_raw_weight >= 99.9 and not nav_held:
            bars_52w = full_bars[-252:]
            high_52w = round(max((b.high for b in bars_52w), default=0.0), 2)
            low_52w = round(min((b.low for b in bars_52w if b.low > 0), default=0.0), 2)
            latest_close_52w = bars_52w[-1].close if bars_52w else 0.0
            drawdown_52w_pct = (
                round(((latest_close_52w - high_52w) / high_52w) * 100.0, 2) if high_52w > 0 else 0.0
            )
        else:
            high_52w = 0.0
            low_52w = 0.0
            drawdown_52w_pct = 0.0

        # 5) Compute period statistics on the displayed window
        p_open = display_bars[0].open
        p_close = display_bars[-1].close
        p_ret = round(((p_close - p_open) / p_open) * 100.0, 2) if p_open > 0 else 0.0
        p_high = round(max(b.high for b in display_bars), 2)
        p_low = round(min(b.low for b in display_bars), 2)
        prev_c = display_bars[-2].close if len(display_bars) >= 2 else p_open
        latest_chg = round(((p_close - prev_c) / prev_c) * 100.0, 2) if prev_c > 0 else 0.0

        peak_c = display_bars[0].close
        max_dd = 0.0
        daily_rets: list[float] = []
        for i, b in enumerate(display_bars):
            if b.close > peak_c:
                peak_c = b.close
            if peak_c > 0:
                dd = ((b.close - peak_c) / peak_c) * 100.0
                if dd < max_dd:
                    max_dd = dd
            if i > 0 and display_bars[i - 1].close > 0:
                daily_rets.append((b.close - display_bars[i - 1].close) / display_bars[i - 1].close)

        ann_vol: Optional[float] = None
        if len(daily_rets) >= 5:
            mean_r = sum(daily_rets) / len(daily_rets)
            var_r = sum((r - mean_r) ** 2 for r in daily_rets) / (len(daily_rets) - 1)
            ann_vol = round(math.sqrt(max(var_r, 0.0)) * math.sqrt(252.0) * 100.0, 2)

        return {
            "data_source": data_source,
            "bars": [b.model_dump() for b in display_bars],
            "ma5": ma5,
            "ma20": ma20,
            "ma60": ma60,
            "included_symbols": included_symbols,
            "missing_symbols": missing_symbols,
            "coverage_weight_pct": round(covered_raw_weight, 2),
            "nav_anchored": nav_anchored,
            "uses_base_prices": uses_base_prices,
            "base_nav": round(base_nav, 2),
            "cost_basis_nav": cost_basis_nav,
            "high_52w": high_52w,
            "low_52w": low_52w,
            "drawdown_pct": drawdown_52w_pct,
            # Real common coverage start across ALL included constituents (late IPOs clamp this forward)
            "coverage_start_date": start_date,
            "requested_start_date": display_start,
            "limited_by_listing": bool(limited_by_listing),
            "stats": {
                "start_date": display_bars[0].time,
                "end_date": display_bars[-1].time,
                "bar_count": len(display_bars),
                "period_open": p_open,
                "period_close": p_close,
                "period_return_pct": p_ret,
                "period_high": p_high,
                "period_low": p_low,
                "latest_change_pct": latest_chg,
                "max_drawdown_pct": round(max_dd, 2),
                "annualized_volatility_pct": ann_vol,
            },
            "warnings": warnings,
        }

    def _prefetch_and_read_etf_quotes_bounded(
        self, symbols: list[str], *, paper_budget_sec: float = 2.5
    ) -> dict[str, Quote]:
        """R2-P2-1 / Phase 11 R2 P3-2: Run ONE bounded parallel quote prefetch for Paper or ONE batch
        snapshot prefetch for healthy Live brokers, NEVER falling back to per-symbol active broker
        snapshot calls (`broker.get_quote(s)`) on Shioaji or after a failed batch prefetch!
        """
        is_paper = isinstance(self.broker, PaperBroker)
        use_md_cache = is_paper or (not self.broker.is_healthy())
        is_shioaji = isinstance(self.broker, (ShioajiUSBroker, ShioajiTWBroker))
        prefetch_failed = False
        if symbols:
            if is_paper:
                if self.market_data.enable_live_yahoo:
                    try:
                        self.market_data.prefetch_quotes(symbols, budget_sec=paper_budget_sec)
                    except Exception:
                        prefetch_failed = True
                        logger.warning("Bounded Paper prefetch_quotes failed during ETF K-bars")
            elif is_shioaji and not use_md_cache:
                # Push-first quota saver: ETF previews / K-lines / watchlist rows are read-only browsing ->
                # streaming cache + free sources ONLY (never per-symbol or batch broker `snapshots()`).
                try:
                    self._prefetch_browse_quotes(symbols)
                except Exception:
                    logger.debug("Free browse prefetch failed during ETF K-bars")
            elif not use_md_cache:
                try:
                    self.broker.prefetch_quotes(symbols)
                except Exception:
                    prefetch_failed = True
                    logger.warning("Live broker prefetch_quotes failed during ETF K-bars")
        quotes_map: dict[str, Quote] = {}
        missing_for_yahoo: list[str] = []
        for s in symbols:
            try:
                if use_md_cache:
                    quotes_map[s] = self.market_data.get_cached_or_fallback_quote(s)
                elif is_shioaji:
                    # Fresh stream / free-cache quote first; else free browse quote (never a broker snapshot);
                    # never replace a real cached quote with a static placeholder.
                    cached_q = (
                        self.broker.get_cached_quote_with_age(s)[0]
                        if hasattr(self.broker, "get_cached_quote_with_age")
                        else None
                    )
                    if cached_q is not None and not cached_q.is_stale:
                        quotes_map[s] = cached_q
                    else:
                        bq = self._get_browse_quote(s)
                        quotes_map[s] = (
                            cached_q
                            if (cached_q is not None and bq.source not in ("yahoo", "twse_mis"))
                            else bq
                        )
                elif prefetch_failed:
                    cached_q = (
                        self.broker.get_cached_quote_with_age(s)[0]
                        if hasattr(self.broker, "get_cached_quote_with_age")
                        else None
                    )
                    if cached_q is not None:
                        quotes_map[s] = cached_q
                    else:
                        missing_for_yahoo.append(s)
                else:
                    cached_q = (
                        self.broker.get_cached_quote_with_age(s)[0]
                        if hasattr(self.broker, "get_cached_quote_with_age")
                        else None
                    )
                    quotes_map[s] = cached_q if cached_q is not None else self.broker.get_quote(s)
            except Exception:
                pass
        if missing_for_yahoo:
            if self.market_data.enable_live_yahoo:
                try:
                    self.market_data.prefetch_quotes(
                        missing_for_yahoo, budget_sec=min(float(paper_budget_sec), 1.5)
                    )
                except Exception:
                    logger.debug("Bounded Yahoo fallback prefetch failed for ETF quotes")
            for s in missing_for_yahoo:
                try:
                    cached_q = (
                        self.broker.get_cached_quote_with_age(s)[0]
                        if hasattr(self.broker, "get_cached_quote_with_age")
                        else None
                    )
                    quotes_map[s] = (
                        cached_q
                        if cached_q is not None
                        else self.market_data.get_cached_or_fallback_quote(s)
                    )
                except Exception:
                    pass
        return quotes_map

    def _etf_range_plan(
        self, days: int, range_key: Optional[str]
    ) -> tuple[int, int, bool, Optional[str], Optional[str]]:
        """Return `(days_clamped, fetch_days, use_long, history_start, display_start)` for ETF K-lines.
        Legacy `days` keeps bar-count semantics; `range_key` uses calendar windows (+~120d MA60 warm-up)."""
        if not range_key:
            days_clamped = max(15, min(int(days), 10_000))
            if days_clamped <= 365:
                return days_clamped, min(max(days_clamped + 65, 260), 450), False, None, None
            return days_clamped, days_clamped + 65, True, None, None
        today_mkt = datetime.now(TW_TZ if self.market == "TW" else ET_TZ).date()
        display_start = range_key_to_start_date(range_key, today_mkt)
        if display_start is None:
            return 10_000, 10_000, True, None, None
        warm_start = (date.fromisoformat(display_start) - timedelta(days=120)).isoformat()
        use_long = warm_start < (today_mkt - timedelta(days=600)).isoformat()
        return 10_000, 450, use_long, (warm_start if use_long else None), display_start

    def get_custom_etf_kbars(
        self, etf_id: str, days: int = 120, *, range_key: Optional[str] = None
    ) -> Optional[dict[str, Any]]:
        """Read-only lock-free synthetic K-line history for a created Custom ETF (split-adjusted NAV weighting)."""
        etf = self.db.get_custom_etf_checked(etf_id)
        if etf is None:
            return None
        days_clamped, fetch_days, use_long, hist_start, display_start = self._etf_range_plan(days, range_key)
        specs = [(c.symbol, float(c.target_weight_pct)) for c in etf.constituents]
        syms = [s for s, _ in specs]

        bars_by_sym, _src_map, data_source = self._fetch_etf_constituent_kbars(
            syms,
            fetch_days,
            use_long_history=use_long,
            history_start=hist_start,
            timeout_sec=12.0 if use_long else 6.5,
        )
        quotes_map = self._prefetch_and_read_etf_quotes_bounded(syms)

        live_nav, _nav_ret, nav_held, _missing_q_syms, unverified_split_syms = (
            self._evaluate_etf_virtual_nav(etf, quotes_map)
        )
        enriched = self._enrich_custom_etf(etf, quotes_map=quotes_map)
        extra_warnings: list[str] = []
        bp_date = (etf.base_prices_date or "").strip()
        req_d = self._effective_base_price_et_date()

        # R3-P3-2: If ANY held constituent (`c.shares > 0`) experienced a stock split since holding began
        # (or since `base_prices_date` when no fill records exist), hide `cost_basis_nav` with a clear warning
        # because local `c.shares` is not yet split-reconciled with the broker!
        held_split_syms: list[str] = []
        for c in etf.constituents:
            if c.shares <= 0:
                continue
            hold_since = (
                self.db.get_custom_etf_open_hold_et_date(etf.id, c.symbol)
                or self._get_etf_symbol_base_date(etf, c.symbol)
            )
            if hold_since:
                h_factor, _ = self.market_data.get_split_factor_checked(
                    c.symbol,
                    hold_since,
                    required_et_date=req_d,
                    require_verified=False,
                )
                if abs(h_factor - 1.0) > 1e-6:
                    held_split_syms.append(c.symbol)

        cost_basis_nav: Optional[float] = None
        if held_split_syms:
            extra_warnings.append(
                f"成分股 {', '.join(sorted(set(held_split_syms)))} 持倉期間曾發生拆合股，本機持股數尚未完成{'' if self._is_paper_broker() else '券商'}拆合股對帳校正，已暫時隱藏持倉成本參考線以免失真"
            )
        elif (
            not nav_held
            and enriched.get("total_shares", 0) > 0
            and enriched.get("market_value_usd", 0.0) > 0
            and enriched.get("total_cost_basis_usd", 0.0) > 0
            and live_nav > 0
        ):
            cost_basis_nav = round(
                live_nav * (float(enriched["total_cost_basis_usd"]) / float(enriched["market_value_usd"])),
                2,
            )

        adj_base_prices: Optional[dict[str, float]] = None
        if etf.base_prices:
            adj_base_prices = {}
            for sym in syms:
                adj_p, _fac, _ok = self._get_split_adjusted_base_price_checked(
                    etf, sym, required_et_date=req_d, until_et_date=""
                )
                if adj_p > 0:
                    adj_base_prices[sym] = adj_p

        res = self._build_synthetic_etf_kbars(
            constituent_specs=specs,
            bars_by_sym=bars_by_sym,
            live_quotes_by_sym=quotes_map,
            days=days_clamped,
            base_prices=adj_base_prices,
            base_nav=float(etf.base_nav or 100.0),
            cost_basis_nav=cost_basis_nav,
            data_source=data_source,
            nav_held=nav_held,
            base_prices_date=bp_date,
            base_prices_dates=dict(etf.base_prices_dates or {}),
            base_prices_sources=dict(etf.base_prices_sources or {}),
            base_prices_date_inferred=bool(etf.base_prices_date_inferred),
            unverified_split_syms=unverified_split_syms,
            extra_warnings=extra_warnings,
            display_start=display_start,
        )
        # Phase 11 P3-5: Fold live_nav into 52W high/low/drawdown when series is on verified base_prices scale!
        if (
            res.get("uses_base_prices")
            and not (res.get("missing_symbols") or [])
            and float(res.get("coverage_weight_pct") or 0.0) >= 99.9
            and not nav_held
            and live_nav > 0
            and float(res.get("high_52w") or 0.0) > 0
        ):
            hi_52 = round(max(float(res["high_52w"]), live_nav), 2)
            lo_raw = float(res.get("low_52w") or 0.0)
            lo_52 = round(min(lo_raw, live_nav), 2) if lo_raw > 0 else round(live_nav, 2)
            res["high_52w"] = hi_52
            res["low_52w"] = lo_52
            res["drawdown_pct"] = round(((live_nav - hi_52) / hi_52) * 100.0, 2) if hi_52 > 0 else 0.0
        return {
            "etf_id": etf.id,
            "ticker": etf.ticker,
            "name": etf.name,
            "days": days_clamped,
            "range": (range_key or "").lower() or None,
            "virtual_nav": live_nav,
            "nav_verified": not nav_held,
            "day_change_pct": float(enriched.get("day_change_pct") or 0.0),
            **res,
        }

    def get_bipartisan_theme_kbars(
        self, theme_id: str, days: int = 120, *, range_key: Optional[str] = None
    ) -> Optional[dict[str, Any]]:
        """Read-only lock-free synthetic K-line preview for any US or Taiwan curated ETF theme (base 100)."""
        tid = (theme_id or "").strip()
        # P2-14: Support BOTH Taiwan (`TW_ETF_THEMES_BY_ID`) AND US (`BIPARTISAN_THEMES_BY_ID`) themes!
        theme = TW_ETF_THEMES_BY_ID.get(tid) or BIPARTISAN_THEMES_BY_ID.get(tid)
        if theme is None:
            return None
        days_clamped, fetch_days, use_long, hist_start, display_start = self._etf_range_plan(days, range_key)
        if not range_key and days_clamped <= 365:
            fetch_days = min(max(days_clamped + 65, 120), 450)
        specs = [(str(c["symbol"]), float(c["target_weight_pct"])) for c in theme["constituents"]]
        syms = [s for s, _ in specs]

        bars_by_sym, _src_map, data_source = self._fetch_etf_constituent_kbars(
            syms,
            fetch_days,
            use_long_history=use_long,
            history_start=hist_start,
            timeout_sec=12.0 if use_long else 6.5,
        )
        quotes_map = self._prefetch_and_read_etf_quotes_bounded(syms)

        res = self._build_synthetic_etf_kbars(
            constituent_specs=specs,
            bars_by_sym=bars_by_sym,
            live_quotes_by_sym=quotes_map,
            days=days_clamped,
            base_prices=None,
            base_nav=100.0,
            cost_basis_nav=None,
            data_source=data_source,
            nav_held=False,
            display_start=display_start,
        )
        return {
            "theme_id": theme["id"],
            "ticker": theme["suggested_ticker"],
            "name": theme["name"],
            "days": days_clamped,
            "range": (range_key or "").lower() or None,
            "virtual_nav": res["stats"]["period_close"] if res.get("stats") else 100.0,
            "day_change_pct": res["stats"]["latest_change_pct"] if res.get("stats") else 0.0,
            **res,
        }

    def create_custom_etf(
        self, req: CreateCustomETFRequest, idempotency_key: Optional[str] = None
    ) -> dict[str, Any]:
        check_mutation_cancelled("create_custom_etf_pre")
        eff_idem = (idempotency_key or req.idempotency_key or "").strip() or None
        if eff_idem and "|" in eff_idem:
            raise ValueError("無效的 X-Idempotency-Key 格式")
        # P1-13: Validate every constituent symbol matches this account's market (US vs TW)!
        syms = [self._validate_symbol_for_market(c.symbol) for c in req.constituents]
        try:
            self.broker.prefetch_quotes(syms)
        except Exception:
            logger.exception("Prefetch quotes failed during create_custom_etf")
        quotes = {s: self.broker.get_quote(s) for s in syms}
        is_paper = self._is_paper_broker()
        eff_create_d = self._effective_base_price_et_date()
        # R5-P2-3 / R6-P3-1: Before acquiring `_mutation_lock`, ALWAYS force-refetch Yahoo quotes & splits
        # (`force_refetch=True`) so even right after a server restart (when SQLite has today's sync date
        # but RAM has no Yahoo price yet!) the live-vs-Yahoo divergence check actually runs!
        if not is_paper:
            if self.market_data.enable_live_yahoo:
                try:
                    self.market_data.ensure_splits_synced_bounded(
                        syms, eff_create_d, budget_sec=2.5, force_refetch=True
                    )
                except Exception:
                    logger.warning("Pre-create bounded split sync failed for ETF %s", req.ticker)
            self._check_live_vs_yahoo_price_divergence(
                syms, quotes, eff_create_d, action_label="建立自組 ETF"
            )

        with self._mutation_lock("create_custom_etf"):
            if eff_idem:
                cached = self.db.get_idempotency_result(eff_idem)
                if cached:
                    if cached.get("kind") != "custom_etf":
                        raise ValueError("此 X-Idempotency-Key 已被其他操作使用，請重新產生識別碼")
                    if cached.get("etf_id"):
                        existing = self.db.get_custom_etf_checked(str(cached["etf_id"]))
                        if existing is not None:
                            return self._enrich_custom_etf(existing, quotes_map=quotes)

            existing_etfs, corrupt_etfs = self.db.list_custom_etfs_safe()
            if corrupt_etfs:
                self._report_corrupt_custom_etfs(corrupt_etfs)
            req_tk = req.ticker.upper()
            if any(e.ticker.upper() == req_tk for e in existing_etfs) or any(
                (c.get("ticker") or "").upper() == req_tk for c in corrupt_etfs
            ):
                raise ValueError(
                    f"此帳號已存在代號為 {req.ticker} 的自組 ETF，請更換其他代號或直接交易既有 ETF"
                )
            # Phase 11 P2-5: Prevent Custom ETF tickers from colliding with constituents, built-in catalog, or TW numeric codes!
            if req_tk in syms:
                raise ValueError(
                    f"自組 ETF 代號 {req.ticker} 不可與成分股代號相同，請改用專屬代號（如加前綴或連字號）"
                )
            if req_tk in WATCHLIST_CATALOG or req_tk in TW_WATCHLIST_CATALOG:
                raise ValueError(
                    f"自組 ETF 代號 {req.ticker} 與系統內建市場標的重複，請更換專屬代號"
                )
            if self.market == "TW" and re.match(r"^\d{4,6}[A-Z]?$", req_tk):
                raise ValueError(
                    f"台股自組 ETF 代號 {req.ticker} 不可使用純數字上市櫃個股代號格式，請改用英數代號（如 TW-AI）"
                )

            # P2-14: Look up BOTH US & TW theme catalogs for category badge & thesis metadata!
            theme_meta = TW_ETF_THEMES_BY_ID.get(req.theme_id) or BIPARTISAN_THEMES_BY_ID.get(req.theme_id)
            theme_label = (
                (req.theme_label or "").strip()
                or (theme_meta["category_badge"] if theme_meta else "自訂主題")
            )
            thesis = (
                (req.bipartisan_thesis or "").strip()
                or (theme_meta["bipartisan_thesis"] if theme_meta else "")
            )

            constituents: list[CustomETFConstituent] = []
            base_prices: dict[str, float] = {}
            base_prices_dates: dict[str, str] = {}
            base_prices_sources: dict[str, str] = {}
            for c_in in req.constituents:
                fb = ETF_CONSTITUENT_FALLBACK_QUOTES.get(c_in.symbol) or {}
                q = quotes[c_in.symbol]
                # P2-5 & R2-1 & R4-P2-2 & R5-P2-2: Store per-symbol quote session date & source provenance!
                if self._is_quote_usable_for_valuation(q):
                    base_prices[c_in.symbol] = round(float(q.price), 4)
                    base_prices_dates[c_in.symbol] = self._quote_effective_et_date(q, eff_create_d)
                    base_prices_sources[c_in.symbol] = self._classify_quote_base_source(q)
                constituents.append(
                    CustomETFConstituent(
                        symbol=c_in.symbol,
                        name_zh=(c_in.name_zh or "").strip() or str(fb.get("name_zh", "")),
                        role=(c_in.role or "").strip(),
                        target_weight_pct=round(float(c_in.target_weight_pct), 2),
                    )
                )

            etf = CustomETF(
                id=f"etf-{req.ticker.lower()}-{uuid.uuid4().hex[:6]}",
                ticker=req.ticker,
                name=req.name,
                theme_id=req.theme_id or "custom",
                theme_label=theme_label,
                bipartisan_thesis=thesis,
                broker_mode=self.broker.broker_type,
                slippage_limit_pct=round(float(req.slippage_limit_pct), 2),
                constituents=constituents,
                base_nav=100.0,
                base_prices=base_prices,
                base_prices_date=min(base_prices_dates.values()) if base_prices_dates else "",
                base_prices_dates=base_prices_dates,
                base_prices_sources=base_prices_sources,
                base_prices_date_inferred=False,
                idempotency_key=eff_idem,
            )
            check_mutation_cancelled("create_custom_etf_commit")
            with self.db.atomic():
                self.db.save_custom_etf(etf)
                if eff_idem:
                    self.db.save_idempotency_result(
                        eff_idem, {"kind": "custom_etf", "etf_id": etf.id}
                    )
            enriched = self._enrich_custom_etf(etf, quotes_map=quotes)
            self._emit("custom_etf_created", enriched)
            return enriched

    def update_custom_etf(
        self, etf_id: str, req: UpdateCustomETFRequest
    ) -> Optional[dict[str, Any]]:
        check_mutation_cancelled("update_custom_etf_pre")
        try:
            etf_pre = self.db.get_custom_etf_checked(etf_id)
        except CorruptRowError as cre:
            self._report_corrupt_custom_etfs(
                [{"etf_id": cre.row_id, "ticker": cre.label, "error": str(cre.cause)}]
            )
            raise ValueError(f"自組 ETF {etf_id} 帳本資料損毀，禁止編輯，請先人工檢查資料庫") from cre
        if not etf_pre:
            return None
        if req.constituents is not None and any(
            c.symbol.upper() == etf_pre.ticker.upper() for c in req.constituents
        ):
            raise ValueError(
                f"成分股代號不可與自組 ETF 本身代號 {etf_pre.ticker} 相同"
            )

        # P2-9: Fetch all needed quotes BEFORE acquiring _mutation_lock!
        pre_syms = list(
            {c.symbol for c in etf_pre.constituents}
            | ({c.symbol for c in req.constituents} if req.constituents is not None else set())
        )
        prefetched_quotes: dict[str, Quote] = {}
        if pre_syms:
            try:
                self.broker.prefetch_quotes(pre_syms)
            except Exception:
                pass
            for s in pre_syms:
                prefetched_quotes[s] = self.broker.get_quote(s)
        # R3-P2-1 / R4-P2-2: Before acquiring `_mutation_lock`, ALWAYS force-refetch Yahoo split data whenever
        # structure/weights are changing (even if already checked earlier today!) so late-published ex-date splits
        # and live-vs-Yahoo price divergence checks run against fresh data!
        if req.constituents is not None and etf_pre.base_prices:
            old_w_pre = {c.symbol: round(float(c.target_weight_pct), 2) for c in etf_pre.constituents}
            new_w_pre = {c.symbol: round(float(c.target_weight_pct), 2) for c in req.constituents}
            if old_w_pre != new_w_pre:
                req_d = self._effective_base_price_et_date()
                try:
                    self.market_data.ensure_splits_synced_bounded(
                        pre_syms, req_d, budget_sec=3.5, force_refetch=True
                    )
                except Exception:
                    logger.warning("Pre-edit bounded split sync failed for ETF %s", etf_id)

        is_paper = self._is_paper_broker()
        with self._mutation_lock("update_custom_etf"):
            try:
                etf = self.db.get_custom_etf_checked(etf_id)
            except CorruptRowError as cre:
                raise ValueError(f"自組 ETF {etf_id} 帳本資料損毀，禁止編輯") from cre
            if not etf:
                return None
            if req.name is not None:
                etf.name = req.name
            if req.slippage_limit_pct is not None:
                etf.slippage_limit_pct = round(float(req.slippage_limit_pct), 2)
            if req.constituents is not None:
                # P1-13: Validate every updated constituent symbol matches this account's market (US vs TW)!
                for c_chk in req.constituents:
                    self._validate_symbol_for_market(c_chk.symbol)
                existing_by_sym = {c.symbol: c for c in etf.constituents}
                new_syms = {c.symbol for c in req.constituents}
                removed_syms = set(existing_by_sym.keys()) - new_syms
                for rsym in sorted(removed_syms):
                    old_c = existing_by_sym[rsym]
                    if old_c.shares > 0:
                        raise ValueError(
                            f"成分股 {rsym} 尚持有 {old_c.shares} 股，請先賣出清倉後再自 ETF 移除"
                        )
                    open_r = self._get_etf_reserved_orders(etf.id, rsym)
                    if open_r:
                        raise ValueError(
                            f"成分股 {rsym} 尚有 {len(open_r)} 筆在途或待核對委託，禁止自 ETF 移除"
                        )
                    comp_r = self._get_etf_active_compensations(etf.id, rsym)
                    if comp_r:
                        raise ValueError(
                            f"成分股 {rsym} 尚有 {len(comp_r)} 筆預約開盤補償單，請先取消後再自 ETF 移除"
                        )
                    tent_r = self._get_etf_tentative_orders(etf.id, rsym)
                    if tent_r:
                        raise ValueError(
                            f"成分股 {rsym} 尚有 {len(tent_r)} 筆待確認成交均價之委託，請待券商明細確認後再移除"
                        )

                old_weights = {c.symbol: round(float(c.target_weight_pct), 2) for c in etf.constituents}
                new_weights = {c.symbol: round(float(c.target_weight_pct), 2) for c in req.constituents}
                structure_changed = old_weights != new_weights

                updated_list: list[CustomETFConstituent] = []
                for c_in in req.constituents:
                    prev = existing_by_sym.get(c_in.symbol)
                    fb = ETF_CONSTITUENT_FALLBACK_QUOTES.get(c_in.symbol) or {}
                    w_clean = round(float(c_in.target_weight_pct), 2)
                    if prev is not None:
                        updated_list.append(
                            prev.model_copy(
                                update={
                                    "target_weight_pct": w_clean,
                                    "name_zh": (c_in.name_zh or "").strip() or prev.name_zh,
                                    "role": (c_in.role or "").strip() or prev.role,
                                }
                            )
                        )
                    else:
                        updated_list.append(
                            CustomETFConstituent(
                                symbol=c_in.symbol,
                                name_zh=(c_in.name_zh or "").strip() or str(fb.get("name_zh", "")),
                                role=(c_in.role or "").strip(),
                                target_weight_pct=w_clean,
                            )
                        )
                if structure_changed:
                    for c in updated_list:
                        if c.symbol not in prefetched_quotes:
                            prefetched_quotes[c.symbol] = self.broker.get_quote(c.symbol)
                    self._validate_etf_weights_for_bots(etf, updated_list, prefetched_quotes)
                    # R2-2: Rebase BEFORE mutating etf.constituents using shared valuation-quote helper!
                    for c in updated_list:
                        if c.symbol not in prefetched_quotes:
                            prefetched_quotes[c.symbol] = self.broker.get_quote(c.symbol)
                    self._rebase_custom_etf_nav(
                        etf,
                        prefetched_quotes,
                        new_constituents=updated_list,
                        require_all_quotes=(not is_paper),
                        allow_unverified_removal=bool(req.allow_unverified_removal),
                    )
                etf.constituents = updated_list

            self.db.save_custom_etf(etf)
            synced_bots = self._sync_etf_definition_to_bots(etf, prefetched_quotes) if req.constituents is not None else 0
            enriched = self._enrich_custom_etf(etf, quotes_map=prefetched_quotes)
            enriched["synced_bots"] = synced_bots
            self._emit("custom_etf_updated", enriched)
            return enriched

    def delete_custom_etf(
        self, etf_id: str, transfer_shares_to_manual: bool = False
    ) -> bool:
        """Safe delete matching `delete_bot`:
        1) Sync fills & cancel all open ETF orders first.
        2) REFUSE deletion if ANY open, `needs_review`, OR `tentative_fill_price` order remains!
        3) REFUSE deletion if ANY constituent holds shares UNLESS `transfer_shares_to_manual=True`
           (atomically merges every constituent's shares & cost basis into `manual_positions`!).
        4) P2-3: Archive ETF's realized_pnl_usd into ledger kv_store so dashboard realized PnL is preserved!
        """
        with self._mutation_lock("delete_custom_etf"):
            try:
                etf = self.db.get_custom_etf_checked(etf_id)
            except CorruptRowError as cre:
                raise ValueError(f"自組 ETF {etf_id} 帳本資料損毀，為保護潛在持倉禁止刪除") from cre
            if not etf:
                return False
            self._assert_etf_deletable(etf)
            self.sync_broker_orders()
            etf = self.db.get_custom_etf_checked(etf_id) or etf
            for o in self.db.list_open_orders():
                if o.bot_id == etf_id and o.leg_type == "custom_etf":
                    self._request_cancel_order(o, f"刪除自組 ETF {etf.ticker} 自動撤單")

            remaining_reserved = self._get_etf_reserved_orders(etf_id)
            if remaining_reserved:
                ids = ", ".join((o.broker_order_id or o.id) for o in remaining_reserved)
                raise ValueError(
                    f"自組 ETF {etf.ticker} 仍有 {len(remaining_reserved)} 筆未確認撤銷／待核對委託（{ids}），禁止刪除！"
                )
            tent_orders = self._get_etf_tentative_orders(etf_id)
            if tent_orders:
                ids = ", ".join((o.broker_order_id or o.id) for o in tent_orders)
                raise ValueError(
                    f"自組 ETF {etf.ticker} 仍有 {len(tent_orders)} 筆待確認最終成交均價之委託（{ids}），請待券商明細確認後再刪除！"
                )
            processing_comps = [
                c for c in self._get_etf_active_compensations(etf_id) if c.status == "processing"
            ]
            if processing_comps:
                raise ValueError(
                    f"自組 ETF {etf.ticker} 有 {len(processing_comps)} 筆開盤補償單正在送單處理中，請稍後再刪除！"
                )

            etf = self.db.get_custom_etf_checked(etf_id) or etf
            held = [c for c in etf.constituents if c.shares > 0]
            if held and not transfer_shares_to_manual:
                held_desc = "、".join(f"{c.symbol} {c.shares} 股" for c in held)
                raise ValueError(
                    f"自組 ETF {etf.ticker} 尚持有成分股（{held_desc}），請先賣出或勾選「轉入手動現股持倉」後再刪除"
                )

            with self.db.atomic():
                if held and transfer_shares_to_manual:
                    for c in held:
                        self._merge_into_manual(c, c.shares, custom_etf_id=etf.id)
                if abs(float(etf.realized_pnl_usd or 0.0)) > 0.0:
                    self.db.add_archived_custom_etf_realized_pnl_usd(float(etf.realized_pnl_usd))
                self.db.cancel_compensation_orders_for_bot(
                    etf_id,
                    f"自組 ETF {etf.ticker} 已刪除，自動取消預約開盤補償單",
                    leg_type="custom_etf",
                )
                self.db.delete_custom_etf(etf_id)
            self._emit("custom_etf_deleted", {"id": etf_id, "ticker": etf.ticker})
            return True

    def _plan_custom_etf_legs(
        self,
        etf: CustomETF,
        req: TradeCustomETFRequest,
        prefetched_quotes: Optional[dict[str, Quote]] = None,
        force_refresh_broker: bool = False,
        read_only: bool = False,
    ) -> dict[str, Any]:
        """Compute exact whole-share basket plan + sequential SinoPac fee breakdown for BUY / SELL / REBALANCE."""
        settings = self.db.get_settings()
        eff_slip = (
            round(float(req.slippage_limit_pct), 2)
            if req.slippage_limit_pct is not None
            else float(etf.slippage_limit_pct)
        )
        syms = [c.symbol for c in etf.constituents]
        quotes: dict[str, Quote] = {}
        missing_syms = [s for s in syms if not (prefetched_quotes and s in prefetched_quotes)]
        if missing_syms:
            self.broker.prefetch_quotes(missing_syms)
        for s in syms:
            if prefetched_quotes and s in prefetched_quotes:
                quotes[s] = prefetched_quotes[s]
            else:
                quotes[s] = self.broker.get_quote(s)

        _, _, other_open_buy_gross = self._get_buy_reservations(read_only=read_only)
        free_cash = self._get_free_broker_cash_usd()
        is_paper = self._is_paper_broker()
        session = self.get_market_session()
        lot_step = etf_execution.quantity_step(self.market, req.tif)
        will_queue = bool(req.queue_for_open or self._must_queue_for_rth(session)
                          or (lot_step > 1 and session.is_preopen_auction))
        scheduled_open = (spot_receipt.tw_scheduled_open(
            session.et_date_str, target_trading_date_for_session(session, "TW"), spot_receipt.tw_open_time("LMT", req.tif))
            if self.market == "TW" else session.next_rth_exec_tw)
        etf_req_rth_ready = bool(session.is_rth and not will_queue)
        fee_rate_est = max(settings.fee_rate_pct, 0.0) / 100.0 if self.market == "US" else 0
        open_etf_orders = self._get_etf_reserved_orders(etf.id)
        active_etf_comps = self._get_etf_active_compensations(etf.id)
        order_flags = self._etf_order_flags(etf.id, open_etf_orders)

        def _leg_ref_price(q: Quote) -> float:
            if (
                will_queue
                and not session.is_rth
                and not q.is_override
                and q.extended_price
                and q.extended_price > 0
            ):
                return round(float(q.extended_price), 2)
            return round(float(q.price), 2)

        def _leg_quote_ok(q: Quote) -> bool:
            if q.is_halted:
                return False
            if is_paper:
                return _leg_ref_price(q) > 0
            if will_queue and not session.is_rth:
                # Off-hours queuing uses latest real Shioaji/Yahoo close or extended print (never static $100
                # placeholders, overrides, or halted stocks); actual RTH open enforces full `_is_quote_tradable`.
                return self._is_quote_usable_for_offhours_planning(q) and _leg_ref_price(q) > 0
            return self._is_quote_tradable(q, require_rth_ready=etf_req_rth_ready)

        planned_legs: list[dict[str, Any]] = []
        warnings: list[str] = []

        if req.action == "BUY":
            budget = round(float(req.budget_usd or 0.0), 2)
            buf_pct = max(float(settings.buy_cash_buffer_pct or 0.0), 0.0)
            # P3-3: If `buy_cash_buffer_pct > 0` and user asked for <= effective free cash (e.g. full balance),
            # scale the basket target spend down to leave the safety cushion instead of rejecting the entire basket!
            probe_gate = self._evaluate_buy_cash_gate(
                0.0,
                force_refresh_broker=force_refresh_broker,
                respect_fail_cache=(not force_refresh_broker),
                symbol=etf.ticker,
                notify_on_block=False,
                read_only=read_only,
                reserve_active_bots=True,
            )
            probe_eff_free = float(probe_gate["effective_free_cash_usd"])
            effective_budget = budget
            buffer_trimmed = False
            if (
                buf_pct > 0
                and probe_gate.get("allowed")
                and budget <= probe_eff_free + 0.01
                and round(budget * (1.0 + buf_pct / 100.0), 2) > probe_eff_free + 0.01
            ):
                effective_budget = round(probe_eff_free / (1.0 + buf_pct / 100.0), 2)
                buffer_trimmed = True
            raw_qtys: dict[str, int] = {}

            lmt_prices: dict[str, float] = {}
            ref_prices: dict[str, float] = {}
            for c in etf.constituents:
                q = quotes[c.symbol]
                ref_p = _leg_ref_price(q)
                ref_prices[c.symbol] = ref_p
                lmt = self._round_market_price(
                    ref_p * (1.0 + eff_slip / 100.0), c.symbol, "up", clamp_action="BUY"
                )
                lmt_prices[c.symbol] = lmt
                leg_budget = allocate(effective_budget, c.target_weight_pct, 100)
                unit = (decimal_amount(lmt) if self.market == "TW"
                        else allocate(lmt, 1 + decimal_amount(fee_rate_est), places=4))
                qty = int(leg_budget // unit) if unit > 0 else 0
                raw_qtys[c.symbol] = max(qty, 0) // lot_step * lot_step

            def _eval_buy_basket(qmap: dict[str, int]) -> tuple[list[dict[str, Any]], float, float, float, float]:
                extra_vol = other_open_buy_gross
                rows: list[dict[str, Any]] = []
                tot_notional = 0.0
                tot_fees = 0.0
                tot_net = tot_reserve = 0.0
                for idx, c in enumerate(etf.constituents):
                    q = quotes[c.symbol]
                    ref_p = ref_prices[c.symbol]
                    lmt = lmt_prices[c.symbol]
                    qty = qmap[c.symbol]
                    tradable = _leg_quote_ok(q)
                    if qty > 0:
                        f = self._calc_fees("BUY", qty, lmt, extra_monthly_vol_usd=extra_vol, symbol=c.symbol, tif=req.tif)
                        extra_vol += f.gross_order_value_usd
                        tot_notional += f.gross_order_value_usd
                        tot_fees += f.total_fees_usd
                        tot_net += f.net_settlement_usd
                        tot_reserve += f.buy_cash_reserve_net
                        rows.append(
                            {
                                "leg_index": idx,
                                "symbol": c.symbol,
                                "name_zh": c.name_zh,
                                "role": c.role,
                                "action": "BUY",
                                "target_weight_pct": c.target_weight_pct,
                                "current_price": ref_p,
                                "limit_price": lmt,
                                "tradable": tradable,
                                "held_shares": c.shares,
                                "free_sell_shares": self._get_free_etf_sell_shares(etf, c.symbol),
                                "planned_shares": qty,
                                "estimated_notional_usd": f.gross_order_value_usd,
                                "estimated_fee_usd": f.total_fees_usd,
                                "net_settlement_usd": f.net_settlement_usd,
                                "buy_cash_reserve_usd": f.buy_cash_reserve_net,
                                "tw_lot_summary_zh": f.tw_lot_summary_zh,
                                "tw_saved_fee_twd": f.tw_saved_fee_twd,
                                "tw_legs": f.tw_legs,
                                "skipped_reason": "",
                            }
                        )
                    else:
                        rows.append(
                            {
                                "leg_index": idx,
                                "symbol": c.symbol,
                                "name_zh": c.name_zh,
                                "role": c.role,
                                "action": "BUY",
                                "target_weight_pct": c.target_weight_pct,
                                "current_price": ref_p,
                                "limit_price": lmt,
                                "tradable": tradable,
                                "held_shares": c.shares,
                                "free_sell_shares": self._get_free_etf_sell_shares(etf, c.symbol),
                                "planned_shares": 0,
                                "estimated_notional_usd": 0.0,
                                "estimated_fee_usd": 0.0,
                                "net_settlement_usd": 0.0,
                                "buy_cash_reserve_usd": 0.0,
                                "skipped_reason": f"權重配額不足買 1 股（限價約 {'NT$' if self.market == 'TW' else '$'}{lmt:.2f}）",
                            }
                        )
                return rows, round(tot_notional, 2), round(tot_fees, 2), round(tot_net, 2), cents(tot_reserve)

            rows, tot_notional, tot_fees, tot_net, tot_reserve = _eval_buy_basket(raw_qtys)
            # P2-8 / P3-3: Trim against `effective_budget` (leaves safety buffer cushion when budget == cash!)
            scale_iters = 0
            while tot_reserve > effective_budget and sum(raw_qtys.values()) > 0 and scale_iters < 12:
                scale_iters += 1
                one_round_cost = sum(
                    lmt_prices[c.symbol] * lot_step for c in etf.constituents if raw_qtys[c.symbol] > 0
                )
                overshoot = tot_reserve - effective_budget
                if overshoot <= max(one_round_cost * 2.0, 0.01):
                    break
                scale = max(min((effective_budget / tot_reserve) * 0.9995, 0.999), 0.01)
                changed = False
                for c in etf.constituents:
                    cur_q = raw_qtys[c.symbol]
                    if cur_q <= lot_step:
                        # Keep at least one legal lot until the exact overweight trim.
                        continue
                    nxt_q = max(1, math.floor(cur_q * scale / lot_step)) * lot_step
                    if nxt_q < cur_q:
                        raw_qtys[c.symbol] = nxt_q
                        changed = True
                if not changed:
                    break
                rows, tot_notional, tot_fees, tot_net, tot_reserve = _eval_buy_basket(raw_qtys)

            guard_iters = 0
            while tot_reserve > effective_budget and sum(raw_qtys.values()) > 0 and guard_iters < 200:
                guard_iters += 1
                best_sym = None
                best_key: tuple[int, float] = (-1, -1e18)
                for c in etf.constituents:
                    q_cur = raw_qtys[c.symbol]
                    if q_cur <= 0:
                        continue
                    leg_target = max(effective_budget * c.target_weight_pct / 100.0, 1.0)
                    rel_over = ((q_cur * lmt_prices[c.symbol]) - leg_target) / leg_target
                    # Prefer reducing a multi-lot leg to dropping a constituent.
                    cand_key = (1 if q_cur > lot_step else 0, rel_over)
                    if cand_key > best_key:
                        best_key = cand_key
                        best_sym = c.symbol
                if best_sym is None:
                    break
                overshoot = tot_reserve - effective_budget
                max_trim = max(1, raw_qtys[best_sym] // lot_step - 1)
                step = 1
                lot_price = lmt_prices[best_sym] * lot_step
                if lot_price > 0 and overshoot > lot_price * 4:
                    step = min(
                        max(1, int(overshoot // max(lot_price * 2.0, 0.01))),
                        max_trim,
                    )
                raw_qtys[best_sym] = max(raw_qtys[best_sym] - step * lot_step, 0)
                rows, tot_notional, tot_fees, tot_net, tot_reserve = _eval_buy_basket(raw_qtys)

            for r in rows:
                r["actual_weight_pct"] = (
                    round((r["estimated_notional_usd"] / tot_notional) * 100.0, 2)
                    if tot_notional > 0
                    else 0.0
                )
            planned_legs = rows
            executable_legs = [r for r in rows if r["planned_shares"] > 0]
            within_budget = tot_reserve <= effective_budget
            buy_gate = self._evaluate_buy_cash_gate(
                tot_reserve, candidate_gross_usd=tot_notional,
                force_refresh_broker=False,
                symbol=etf.ticker,
                notify_on_block=False,
                read_only=read_only,
                reserve_active_bots=True,
            )
            eff_free_cash = float(buy_gate["effective_free_cash_usd"])
            sufficient_funds = bool(buy_gate["allowed"]) and within_budget
            bad_q = etf_execution.missing_quotes(rows, paper=is_paper)
            has_untradable = bool(bad_q)
            ccy_sym = "NT$" if self.market == "TW" else "$"
            ccy_zh = "台幣" if self.market == "TW" else "美元"
            if buffer_trimmed:
                warnings.append(
                    f"已自動預留 {buf_pct:g}% 防違約安全緩衝，本次實際投入上限調整為 {ccy_sym}{effective_budget:,.2f}。"
                )
            if any(r["planned_shares"] == 0 for r in rows):
                warnings.append("部分高單價成分股因本次權重配額不足 1 股已略過，可調高投入金額以完整配置。")
            if not within_budget:
                warnings.append(
                    f"計入{'' if self.market == 'TW' else '階梯'}手續費後總交割款（{ccy_sym}{tot_reserve:,.2f}）仍超過本次設定預算（{ccy_sym}{budget:,.2f}），請微調預算。"
                )
            elif not buy_gate["allowed"]:
                warnings.append(
                    str(buy_gate.get("reason"))
                    or f"交割戶自由可用{ccy_zh}不足（需 {ccy_sym}{tot_reserve:,.2f}，目前有效可用 {ccy_sym}{eff_free_cash:,.2f}）。"
                )
            if order_flags["has_unclear_orders"]:
                warnings.append(
                    "此自組 ETF 尚有狀態不明或待核對委託，需先至歷史委託結案後才能買進。"
                )
            if has_untradable:
                warnings.append(
                    f"成分股 {', '.join(bad_q)} 無法取得有效真實報價或標的暫停交易，{self._strict_acct_zh()}禁止送單。"
                    if will_queue
                    else f"成分股 {', '.join(bad_q)} 即時報價無法取得或已過期，{self._strict_acct_zh()}禁止送單。"
                )
            return {
                "etf_id": etf.id,
                "ticker": etf.ticker,
                "name": etf.name,
                "action": "BUY",
                "tif": req.tif,
                "slippage_limit_pct": eff_slip,
                "budget_usd": budget,
                "legs": planned_legs,
                "executable_legs_count": len(executable_legs),
                "total_buy_notional_usd": tot_notional,
                "total_sell_notional_usd": 0.0,
                "total_fees_usd": tot_fees,
                "total_buy_net_usd": tot_net,
                "buy_cash_reserve_usd": tot_reserve,
                "total_sell_net_usd": 0.0,
                "unallocated_cash_usd": round(max(budget - tot_reserve, 0.0), 2),
                "free_broker_cash_usd": eff_free_cash,
                "local_free_cash_usd": buy_gate["local_free_cash_usd"],
                "broker_available_cash_usd": buy_gate["broker_available_cash_usd"],
                "effective_required_usd": buy_gate["effective_required_usd"],
                "active_bots_reserve_usd": float(buy_gate.get("active_bots_waiting_usd", 0.0)),
                "protect_active_bot_reserve": bool(settings.protect_active_bot_reserve),
                "anti_default_block_code": buy_gate["block_code"],
                "anti_default_block_reason": buy_gate["reason"],
                "sufficient_funds": sufficient_funds,
                "has_untradable_quotes": has_untradable,
                "open_orders_count": len(open_etf_orders),
                **order_flags,
                "queued_comps_count": len(active_etf_comps),
                "will_queue_for_open": will_queue,
                "scheduled_open_tw": scheduled_open,
                "warnings": warnings,
            }

        if req.action == "SELL":
            ratio = round(float(req.sell_ratio_pct or 100.0), 2)
            extra_vol = 0.0
            tot_sell_notional = 0.0
            tot_fees = 0.0
            tot_sell_net = 0.0
            for idx, c in enumerate(etf.constituents):
                q = quotes[c.symbol]
                ref_p = _leg_ref_price(q)
                lmt = (
                    max(
                        self._round_market_price(
                            ref_p * (1.0 - eff_slip / 100.0), c.symbol, "down", clamp_action="SELL"
                        ),
                        0.01,
                    )
                    if ref_p > 0
                    else 0.0
                )
                free_sh = self._get_free_etf_sell_shares(etf, c.symbol)
                tradable = _leg_quote_ok(q)
                if free_sh <= 0:
                    qty = 0
                    skip = "目前無可賣持股" if c.shares <= 0 else (
                        "所有持股皆有在途／預約賣單鎖定，或為今日買進（T+1 規定次一交易日 08:30 起可賣）"
                        if self.market == "TW"
                        else "所有持股皆有在途或預約賣單鎖定"
                    )
                elif ratio >= 99.99:
                    qty = free_sh
                    skip = ""
                else:
                    qty = min(int(allocate(free_sh, ratio, 100, 0)), free_sh)
                    skip = "" if qty > 0 else "持股數過少，依此比例計算不足 1 股"
                if qty and qty < lot_step:
                    skip = f"{req.tif} 可賣股數不足一張"
                qty = qty // lot_step * lot_step
                if qty > 0:
                    f = self._calc_fees("SELL", qty, lmt, extra_monthly_vol_usd=extra_vol, symbol=c.symbol, tif=req.tif)
                    extra_vol += f.gross_order_value_usd
                    tot_sell_notional += f.gross_order_value_usd
                    tot_fees += f.total_fees_usd
                    tot_sell_net += f.net_settlement_usd
                    planned_legs.append(
                        {
                            "leg_index": idx,
                            "symbol": c.symbol,
                            "name_zh": c.name_zh,
                            "role": c.role,
                            "action": "SELL",
                            "target_weight_pct": c.target_weight_pct,
                            "current_price": ref_p,
                            "limit_price": lmt,
                            "tradable": tradable,
                            "held_shares": c.shares,
                            "free_sell_shares": free_sh,
                            "planned_shares": qty,
                            "estimated_notional_usd": f.gross_order_value_usd,
                            "estimated_fee_usd": f.total_fees_usd,
                            "net_settlement_usd": f.net_settlement_usd,
                            "buy_cash_reserve_usd": None,
                            "tw_lot_summary_zh": f.tw_lot_summary_zh,
                            "tw_saved_fee_twd": f.tw_saved_fee_twd,
                            "tw_legs": f.tw_legs,
                            "actual_weight_pct": 0.0,
                            "skipped_reason": "",
                        }
                    )
                else:
                    planned_legs.append(
                        {
                            "leg_index": idx,
                            "symbol": c.symbol,
                            "name_zh": c.name_zh,
                            "role": c.role,
                            "action": "SELL",
                            "target_weight_pct": c.target_weight_pct,
                            "current_price": ref_p,
                            "limit_price": lmt,
                            "tradable": tradable,
                            "held_shares": c.shares,
                            "free_sell_shares": free_sh,
                            "planned_shares": 0,
                            "estimated_notional_usd": 0.0,
                            "estimated_fee_usd": 0.0,
                            "net_settlement_usd": 0.0,
                            "buy_cash_reserve_usd": None,
                            "actual_weight_pct": 0.0,
                            "skipped_reason": skip,
                        }
                    )
            if order_flags["has_unclear_orders"]:
                warnings.append(
                    "此自組 ETF 尚有待核對委託，需確認狀態後才能執行籃子賣出。"
                )
            if any(c.action == "BUY" or c.status == "processing" for c in active_etf_comps):
                warnings.append(
                    "此自組 ETF 尚有預約買進或送單處理中的開盤補償單，請先取消或待結案後再賣出。"
                )
            bad_sell_q = etf_execution.missing_quotes(planned_legs, paper=is_paper)
            if bad_sell_q:
                warnings.append(
                    f"成分股 {', '.join(bad_sell_q)} 無法取得有效真實報價或標的暫停交易，{self._strict_acct_zh()}禁止送單。"
                    if will_queue
                    else f"成分股 {', '.join(bad_sell_q)} 即時報價無法取得或已過期，{self._strict_acct_zh()}禁止送單。"
                )
            executable_legs = [r for r in planned_legs if r["planned_shares"] > 0]
            return {
                "etf_id": etf.id,
                "ticker": etf.ticker,
                "name": etf.name,
                "action": "SELL",
                "tif": req.tif,
                "slippage_limit_pct": eff_slip,
                "sell_ratio_pct": ratio,
                "legs": planned_legs,
                "executable_legs_count": len(executable_legs),
                "total_buy_notional_usd": 0.0,
                "total_sell_notional_usd": round(tot_sell_notional, 2),
                "total_fees_usd": round(tot_fees, 2),
                "total_buy_net_usd": 0.0,
                "buy_cash_reserve_usd": None,
                "total_sell_net_usd": round(tot_sell_net, 2),
                "unallocated_cash_usd": 0.0,
                "free_broker_cash_usd": free_cash,
                "sufficient_funds": True,
                "has_untradable_quotes": bool(bad_sell_q),
                "open_orders_count": len(open_etf_orders),
                **order_flags,
                "queued_comps_count": len(active_etf_comps),
                "will_queue_for_open": will_queue,
                "scheduled_open_tw": scheduled_open,
                "warnings": warnings,
            }

        # REBALANCE: compute SELL legs first, then BUY legs
        total_mv = sum(c.shares * decimal_amount(_leg_ref_price(quotes[c.symbol])) for c in etf.constituents)
        if total_mv <= 0:
            warnings.append("目前自組 ETF 持倉為 0，請先執行「買進 ETF」建倉後再進行再平衡。")
        sell_legs: list[dict[str, Any]] = []
        buy_legs: list[dict[str, Any]] = []
        hold_legs: list[dict[str, Any]] = []
        # P3-3: Start REBALANCE sequential fee volume at `other_open_buy_gross` so BUY legs match `_submit_order`!
        extra_vol = other_open_buy_gross
        tot_sell_notional = 0.0
        tot_sell_net = 0.0
        tot_buy_notional = 0.0
        tot_buy_net = tot_buy_reserve = 0.0
        tot_fees = 0.0

        for idx, c in enumerate(etf.constituents):
            q = quotes[c.symbol]
            ref_p = _leg_ref_price(q)
            cur_val = c.shares * decimal_amount(ref_p)
            target_val = total_mv * decimal_amount(c.target_weight_pct) / 100
            diff_val = target_val - cur_val
            free_sh = self._get_free_etf_sell_shares(etf, c.symbol)
            tradable = _leg_quote_ok(q)
            if total_mv <= 0 or ref_p <= 0:
                hold_legs.append(
                    {
                        "leg_index": idx,
                        "symbol": c.symbol,
                        "name_zh": c.name_zh,
                        "role": c.role,
                        "action": "HOLD",
                        "target_weight_pct": c.target_weight_pct,
                        "current_price": ref_p,
                        "limit_price": ref_p,
                        "tradable": tradable,
                        "held_shares": c.shares,
                        "free_sell_shares": free_sh,
                        "planned_shares": 0,
                        "estimated_notional_usd": 0.0,
                        "estimated_fee_usd": 0.0,
                        "net_settlement_usd": 0.0,
                        "buy_cash_reserve_usd": None,
                        "actual_weight_pct": 0.0,
                        "skipped_reason": "無持倉",
                    }
                )
                continue
            if diff_val <= -decimal_amount(ref_p):
                lmt = max(
                    self._round_market_price(
                        ref_p * (1.0 - eff_slip / 100.0), c.symbol, "down", clamp_action="SELL"
                    ),
                    0.01,
                )
                qty = min(int((-diff_val) // decimal_amount(ref_p)), free_sh) // lot_step * lot_step
                if qty > 0:
                    f = self._calc_fees("SELL", qty, lmt, extra_monthly_vol_usd=extra_vol, symbol=c.symbol, tif=req.tif)
                    extra_vol += f.gross_order_value_usd
                    tot_sell_notional += f.gross_order_value_usd
                    tot_sell_net += f.net_settlement_usd
                    tot_fees += f.total_fees_usd
                    sell_legs.append(
                        {
                            "leg_index": idx,
                            "symbol": c.symbol,
                            "name_zh": c.name_zh,
                            "role": c.role,
                            "action": "SELL",
                            "target_weight_pct": c.target_weight_pct,
                            "current_price": ref_p,
                            "limit_price": lmt,
                            "tradable": tradable,
                            "held_shares": c.shares,
                            "free_sell_shares": free_sh,
                            "planned_shares": qty,
                            "estimated_notional_usd": f.gross_order_value_usd,
                            "estimated_fee_usd": f.total_fees_usd,
                            "net_settlement_usd": f.net_settlement_usd,
                            "buy_cash_reserve_usd": None,
                            "tw_lot_summary_zh": f.tw_lot_summary_zh,
                            "tw_saved_fee_twd": f.tw_saved_fee_twd,
                            "tw_legs": f.tw_legs,
                            "actual_weight_pct": ledger_number(cur_val, 100, total_mv, 2),
                            "skipped_reason": "",
                        }
                    )
                    continue
            elif diff_val >= decimal_amount(ref_p):
                lmt = self._round_market_price(
                    ref_p * (1.0 + eff_slip / 100.0), c.symbol, "up", clamp_action="BUY"
                )
                if self.market == "TW":
                    qty = self._calc_max_buyable_shares(lmt, cents(diff_val), symbol=c.symbol, tif=req.tif)
                else:
                    unit = decimal_amount(lmt) * (1 + decimal_amount(fee_rate_est))
                    qty = int(diff_val // max(unit, decimal_amount(".01")))
                if qty > 0:
                    f = self._calc_fees("BUY", qty, lmt, extra_monthly_vol_usd=extra_vol, symbol=c.symbol, tif=req.tif)
                    extra_vol += f.gross_order_value_usd
                    tot_buy_notional += f.gross_order_value_usd
                    tot_buy_net += f.net_settlement_usd
                    tot_buy_reserve += f.buy_cash_reserve_net
                    tot_fees += f.total_fees_usd
                    buy_legs.append(
                        {
                            "leg_index": idx,
                            "symbol": c.symbol,
                            "name_zh": c.name_zh,
                            "role": c.role,
                            "action": "BUY",
                            "target_weight_pct": c.target_weight_pct,
                            "current_price": ref_p,
                            "limit_price": lmt,
                            "tradable": tradable,
                            "held_shares": c.shares,
                            "free_sell_shares": free_sh,
                            "planned_shares": qty,
                            "estimated_notional_usd": f.gross_order_value_usd,
                            "estimated_fee_usd": f.total_fees_usd,
                            "net_settlement_usd": f.net_settlement_usd,
                            "buy_cash_reserve_usd": f.buy_cash_reserve_net,
                            "tw_lot_summary_zh": f.tw_lot_summary_zh,
                            "tw_saved_fee_twd": f.tw_saved_fee_twd,
                            "tw_legs": f.tw_legs,
                            "actual_weight_pct": ledger_number(cur_val, 100, total_mv, 2),
                            "skipped_reason": "",
                        }
                    )
                    continue

            hold_legs.append(
                {
                    "leg_index": idx,
                    "symbol": c.symbol,
                    "name_zh": c.name_zh,
                    "role": c.role,
                    "action": "HOLD",
                    "target_weight_pct": c.target_weight_pct,
                    "current_price": ref_p,
                    "limit_price": ref_p,
                    "tradable": tradable,
                    "held_shares": c.shares,
                    "free_sell_shares": free_sh,
                    "planned_shares": 0,
                    "estimated_notional_usd": 0.0,
                    "estimated_fee_usd": 0.0,
                    "net_settlement_usd": 0.0,
                    "buy_cash_reserve_usd": None,
                    "actual_weight_pct": ledger_number(cur_val, 100, total_mv, 2) if total_mv > 0 else 0.0,
                    "skipped_reason": "權重偏差未達 1 股，維持不動",
                }
            )

        # Critical live safety: non-paper SELL legs are async -> NEVER count unsettled SELL proceeds as BUY cash!
        reb_gate: Optional[dict[str, Any]] = None
        bot_wait_r = self._get_active_bots_waiting_reserve(settings)
        bot_res_r = bot_wait_r if settings.protect_active_bot_reserve else 0.0
        prot_free_r = round(max(free_cash - bot_res_r, 0.0), 2)
        eff_free_cash = prot_free_r
        ccy_sym_r = "NT$" if self.market == "TW" else "$"
        ccy_zh_r = "台幣" if self.market == "TW" else "美元"
        if not buy_legs:
            sufficient_funds = True
        elif is_paper:
            buf_pct = max(float(settings.buy_cash_buffer_pct or 0.0), 0.0)
            eff_buy_req = round(tot_buy_reserve * (1.0 + buf_pct / 100.0), 2)
            avail_for_buy = round(max(free_cash + tot_sell_net - bot_res_r, 0.0), 2)
            sufficient_funds = avail_for_buy + 1e-6 >= eff_buy_req
            if not sufficient_funds:
                buf_txt = f"（含 {buf_pct:g}% 安全緩衝後需 {ccy_sym_r}{eff_buy_req:,.2f}）" if buf_pct > 0 else ""
                bot_txt = f"，已扣除運行中機器人預留 {ccy_sym_r}{bot_res_r:,.2f}" if bot_res_r > 0.01 else ""
                warnings.append(
                    f"再平衡買進所需{ccy_zh_r}不足（需 {ccy_sym_r}{tot_buy_reserve:,.2f}{buf_txt}，賣出回補後可用 {ccy_sym_r}{avail_for_buy:,.2f}{bot_txt}）。"
                )
        else:
            reb_gate = self._evaluate_buy_cash_gate(
                tot_buy_reserve, candidate_gross_usd=tot_buy_notional,
                force_refresh_broker=force_refresh_broker,
                respect_fail_cache=(not force_refresh_broker),
                symbol=etf.ticker,
                notify_on_block=False,
                read_only=read_only,
                reserve_active_bots=True,
            )
            eff_free_cash = float(reb_gate["effective_free_cash_usd"])
            prot_free_r = float(reb_gate["local_free_cash_usd"])
            bot_wait_r = float(reb_gate.get("active_bots_waiting_usd", bot_wait_r))
            sufficient_funds = bool(reb_gate["allowed"])
            if not sufficient_funds:
                warnings.append(
                    str(reb_gate.get("reason"))
                    or f"實盤／模擬盤賣單非即時入帳，再平衡買單需使用現有交割戶自由{ccy_zh_r}（需 {ccy_sym_r}{tot_buy_reserve:,.2f}，目前有效可用 {ccy_sym_r}{eff_free_cash:,.2f}）。"
                )
        if open_etf_orders:
            warnings.append(
                f"此自組 ETF 尚有 {len(open_etf_orders)} 筆在途或待核對委託，需待結案後再執行再平衡。"
            )
        if active_etf_comps:
            warnings.append(
                f"此自組 ETF 尚有 {len(active_etf_comps)} 筆預約開盤補償單，請先取消或待開盤執行完畢後再執行再平衡。"
            )
        planned_legs = sell_legs + buy_legs + hold_legs
        executable_legs = sell_legs + buy_legs
        bad_reb_q = etf_execution.missing_quotes(planned_legs, paper=is_paper, action="REBALANCE")
        if bad_reb_q:
            warnings.append(
                f"成分股 {', '.join(bad_reb_q)} 無法取得有效真實報價或標的暫停交易，{self._strict_acct_zh()}禁止送單。"
                if will_queue
                else f"成分股 {', '.join(bad_reb_q)} 即時報價無法取得或已過期，{self._strict_acct_zh()}禁止送單。"
            )
        return {
            "etf_id": etf.id,
            "ticker": etf.ticker,
            "name": etf.name,
            "action": "REBALANCE",
            "tif": req.tif,
            "slippage_limit_pct": eff_slip,
            "legs": planned_legs,
            "executable_legs_count": len(executable_legs),
            "total_buy_notional_usd": round(tot_buy_notional, 2),
            "total_sell_notional_usd": round(tot_sell_notional, 2),
            "total_fees_usd": round(tot_fees, 2),
            "total_buy_net_usd": round(tot_buy_net, 2),
            "buy_cash_reserve_usd": cents(tot_buy_reserve),
            "total_sell_net_usd": round(tot_sell_net, 2),
            "unallocated_cash_usd": 0.0,
            "free_broker_cash_usd": eff_free_cash,
            "local_free_cash_usd": prot_free_r,
            "broker_available_cash_usd": (
                reb_gate.get("broker_available_cash_usd") if reb_gate is not None else None
            ),
            "active_bots_reserve_usd": bot_wait_r,
            "protect_active_bot_reserve": bool(settings.protect_active_bot_reserve),
            "anti_default_block_code": (
                reb_gate.get("block_code", "") if reb_gate is not None else ""
            ),
            "anti_default_block_reason": (
                reb_gate.get("reason", "") if reb_gate is not None else ""
            ),
            "sufficient_funds": sufficient_funds,
            "has_untradable_quotes": bool(bad_reb_q),
            "open_orders_count": len(open_etf_orders),
            **order_flags,
            "queued_comps_count": len(active_etf_comps),
            "will_queue_for_open": will_queue,
            "scheduled_open_tw": scheduled_open,
            "warnings": warnings,
        }

    def preview_custom_etf_trade(
        self, etf_id: str, req: TradeCustomETFRequest
    ) -> dict[str, Any]:
        try:
            etf = self.db.get_custom_etf_checked(etf_id)
        except CorruptRowError as cre:
            raise ValueError(f"自組 ETF {etf_id} 帳本資料損毀，無法試算") from cre
        if not etf:
            raise ValueError("找不到該自組 ETF")
        return self._plan_custom_etf_legs(etf, req, read_only=True)

    def _format_etf_basket_message(
        self,
        ticker: str,
        planned_count: int,
        unknown_cnt: int,
        skipped_cnt: int,
        aborted_reason: str,
    ) -> str:
        parts: list[str] = []
        if unknown_cnt > 0:
            parts.append(
                f"自組 ETF {ticker} 有 {unknown_cnt} 筆成分股委託狀態不明，請先檢查{self._broker_check_hint()}，切勿重複送單"
            )
        ccy_zh_msg = "台幣" if self.market == "TW" else "美元"
        reason_zh_map = {
            "kill_switch": "緊急急停啟動",
            "timeout": "HTTP 請求逾時",
            "broker_unhealthy": "券商連線異常",
            "unknown_order": "遇到狀態不明委託",
            "resume_pending": "等待續送條件確認",
            "cancelled": "取消剩餘續送計畫",
            "rebalance_sell_failed": "再平衡賣單零成交終止",
            "balance_unavailable": f"券商即時{ccy_zh_msg}餘額暫無法驗證",
            "cash_mismatch": f"券商實盤{ccy_zh_msg}低於本機帳本（防違約鎖定）",
        }
        if aborted_reason:
            r_zh = reason_zh_map.get(aborted_reason, aborted_reason)
            parts.append(
                f"籃子原計畫 {planned_count} 檔，因「{r_zh}」中途已中止，尚有 {skipped_cnt} 檔未送出"
            )
        elif skipped_cnt > 0:
            parts.append(f"籃子原計畫 {planned_count} 檔，其中 {skipped_cnt} 檔未送出（略過）")
        return "；".join(parts)

    def _build_custom_etf_trade_replay(
        self,
        etf: CustomETF,
        existing_orders: list[OrderRecord],
        action: str,
        aborted_reason: str = "",
        planned_legs_meta: Optional[list[dict[str, Any]]] = None,
        quotes_map: Optional[dict[str, Quote]] = None,
        cached_legs_meta: Optional[list[dict[str, Any]]] = None,
        is_completed_trade: bool = False,
        reject_empty: bool = True,
        cached_etf: Optional[dict] = None,
    ) -> dict[str, Any]:
        """Reconstruct live multi-leg Custom ETF trade receipt strictly from DB `OrderRecord` statuses + saved plan!"""
        leg_results: list[dict[str, Any]] = []
        filled_cnt = 0
        submitted_cnt = 0
        unknown_cnt = 0
        rejected_cnt = 0
        cancelled_cnt = 0
        partial_cancelled_cnt = 0
        skipped_cnt = 0
        # P2-10: Track exact `(symbol, action, sub_leg_idx)` occurrences so multi-leg TW splits never hide missing sub-legs!
        recorded_keys: set[tuple[str, str, int]] = set()
        seen_pair_counts: dict[tuple[str, str], int] = {}
        cached_by_key: dict[tuple[str, str, int], dict[str, Any]] = {}
        cached_pair_counts: dict[tuple[str, str], int] = {}
        for cm in cached_legs_meta or []:
            k_pair = (str(cm.get("symbol") or "").upper(), str(cm.get("action") or "").upper())
            sub_idx = cm.get("sub_leg_idx")
            if sub_idx is None:
                sub_idx = cached_pair_counts.get(k_pair, 0)
                cached_pair_counts[k_pair] = sub_idx + 1
            else:
                sub_idx = int(sub_idx)
            cached_by_key[(k_pair[0], k_pair[1], sub_idx)] = cm

        for ord_rec in existing_orders:
            k_pair = (ord_rec.symbol.upper(), ord_rec.action.upper())
            ord_idem = str(ord_rec.idempotency_key or "")
            sub_idx: Optional[int] = None
            if "|twleg|" in ord_idem:
                tail = ord_idem.rsplit("|twleg|", 1)[-1]
                if tail.isdigit():
                    sub_idx = int(tail)
            elif "|etf|" in ord_idem:
                etf_parts = ord_idem.split("|etf|", 1)[-1].split("|")
                if len(etf_parts) >= 3 and etf_parts[2].isdigit():
                    sub_idx = int(etf_parts[2])
            if sub_idx is None:
                sub_idx = seen_pair_counts.get(k_pair, 0)
            seen_pair_counts[k_pair] = max(seen_pair_counts.get(k_pair, 0), sub_idx + 1)
            recorded_keys.add((k_pair[0], k_pair[1], sub_idx))
            st = ord_rec.status
            if st == "filled":
                filled_cnt += 1
            elif st in ("pending_submit", "unknown", "needs_review"):
                unknown_cnt += 1
            elif st == "rejected":
                rejected_cnt += 1
            elif st == "expired":
                cancelled_cnt += 1
            elif st == "cancelled":
                if int(ord_rec.filled_quantity or 0) > 0:
                    # P3-6: Do NOT mislabel a partially-filled cancelled order as 0-fill cancelled!
                    st = "partially_filled_cancelled"
                    partial_cancelled_cnt += 1
                else:
                    cancelled_cnt += 1
            elif st != "partially_filled":
                submitted_cnt += 1
            leg_results.append(
                {
                    "symbol": ord_rec.symbol,
                    "action": ord_rec.action,
                    "sub_leg_idx": sub_idx,
                    "quantity": ord_rec.quantity,
                    "limit_price": ord_rec.limit_price,
                    "fill_price": ord_rec.fill_price,
                    "status": st,
                    "order": ord_rec.model_dump(),
                    "message": ord_rec.note,
                }
            )

        # P1-2, R2 P3-3 & P2-10: Re-attach any unattempted planned legs (including missing TW split sub-legs!)
        cancelled = aborted_reason in ("cancelled", "rebalance_sell_failed")
        if planned_legs_meta:
            default_skip_status = f"skipped_{aborted_reason}" if aborted_reason else "skipped_unattempted"
            pm_pair_counts: dict[tuple[str, str], int] = {}
            for pm in planned_legs_meta:
                pm_sym = str(pm.get("symbol") or "").upper()
                pm_act = str(pm.get("action") or "").upper()
                pm_sub = pm.get("sub_leg_idx")
                if pm_sub is None:
                    pm_sub = pm_pair_counts.get((pm_sym, pm_act), 0)
                    pm_pair_counts[(pm_sym, pm_act)] = pm_sub + 1
                else:
                    pm_sub = int(pm_sub)
                pm_key = (pm_sym, pm_act, pm_sub)
                if pm_key not in recorded_keys:
                    skipped_cnt += 1
                    orig_skip = cached_by_key.get(pm_key)
                    st_out = (
                        str(orig_skip.get("status") or default_skip_status)
                        if orig_skip and str(orig_skip.get("status") or "").startswith("skipped_")
                        else default_skip_status
                    )
                    msg_out = (
                        str(orig_skip.get("message") or "")
                        if orig_skip and orig_skip.get("message")
                        else "原籃子已中止或未送出此成分股"
                    )
                    if cancelled:
                        st_out, msg_out = "cancelled", "已取消續送，未送出委託"
                        cancelled_cnt += 1
                    leg_results.append(
                        {
                            "symbol": pm_sym,
                            "action": pm_act,
                            "sub_leg_idx": pm_sub,
                            "quantity": int(pm.get("quantity") or 0),
                            "limit_price": float(pm.get("limit_price") or 0.0),
                            "fill_price": None,
                            "status": st_out,
                            "order": None,
                            "message": msg_out,
                        }
                    )

        quantities = etf_execution.quantities(leg_results)
        if (
            reject_empty and not cancelled and existing_orders and not quantities["filled_shares"] and not quantities["working_shares"]
            and not quantities.get("partially_filled_count")
            and filled_cnt == 0
            and submitted_cnt == 0
            and unknown_cnt == 0
            and partial_cancelled_cnt == 0
            and rejected_cnt > 0
        ):
            raise ValueError("先前同識別碼的自組 ETF 委託皆已遭券商拒單，請調整條件後以新單重試")

        planned_count = max(len(planned_legs_meta or []), len(leg_results))
        # R2 P3-3: Only label as `interrupted` if the basket crashed/timed out before finalizing (NOT a normal cash skip!)
        if not aborted_reason and skipped_cnt > 0 and not is_completed_trade:
            aborted_reason = "interrupted"
        has_unknown = unknown_cnt > 0
        msg = self._format_etf_basket_message(
            etf.ticker, planned_count, unknown_cnt, skipped_cnt, aborted_reason
        )
        if cached_etf is None:
            fresh_etf = self.db.get_custom_etf_checked(etf.id) or etf
            etf_view = self._enrich_custom_etf(fresh_etf, quotes_map=quotes_map)
        else:
            # Cancellation must never fetch quotes while holding the write transaction.
            etf_view = {**cached_etf, **self._etf_order_flags(etf.id, self._get_etf_reserved_orders(etf.id))}
        return {
            "etf_id": etf.id,
            "ticker": etf.ticker,
            "action": action,
            **(etf_execution.cancel_receipt(has_unknown, 0) if cancelled else {}),
            "legs": leg_results,
            **quantities,
            "planned_count": planned_count,
            "filled_count": filled_cnt,
            "submitted_count": submitted_cnt,
            "unknown_count": unknown_cnt,
            "rejected_count": rejected_cnt,
            "cancelled_count": cancelled_cnt,
            "partial_cancelled_count": partial_cancelled_cnt,
            "skipped_count": 0 if cancelled else skipped_cnt,
            "unknown": has_unknown,
            "message": msg,
            "aborted_reason": aborted_reason,
            "broker_cash_usd": self.db.get_pools().broker_cash_usd,
            "etf": etf_view,
            "idempotent_replay": True,
        }

    def _build_custom_etf_queued_replay(
        self,
        etf: CustomETF,
        cached_res: dict[str, Any],
        quotes_map: Optional[dict[str, Quote]] = None,
    ) -> dict[str, Any]:
        """P2-2: Rebuild an idempotent replay of a queued Custom ETF basket strictly from LIVE
        `compensation_queue` and `orders` rows (never returning stale `queued=True` after cancel/fill/fail!).
        """
        action = str(cached_res.get("action") or "BUY")
        basket_id = str(cached_res.get("etf_basket_id") or "")
        sched_tw = str(cached_res.get("scheduled_open_tw") or "")
        saved_legs = cached_res.get("legs") if isinstance(cached_res.get("legs"), list) else []

        saved_legs = etf_execution.replay_legs(self.db, etf.id, basket_id, saved_legs)
        partial_cnt = 0
        leg_results: list[dict[str, Any]] = []
        live_comps: list[dict[str, Any]] = []
        active_queued_cnt = 0
        filled_cnt = 0
        submitted_cnt = 0
        unknown_cnt = 0
        rejected_cnt = 0
        cancelled_cnt = 0
        partial_cancelled_cnt = 0
        skipped_cnt = 0

        for lg in saved_legs:
            sym = str(lg.get("symbol") or "").upper().strip()
            act = str(lg.get("action") or "BUY").upper().strip()
            comp_id = str(lg.get("compensation_id") or "")
            qty = int(lg.get("quantity") or 0)
            lmt_p = float(lg.get("limit_price") or 0.0)
            comp: Optional[QueuedCompensationOrder] = None
            if comp_id:
                try:
                    comp = self.db.get_compensation_order(comp_id)
                except Exception:
                    logger.exception("Corrupt compensation row %s during queued replay", comp_id)
            # P3-4: Include ALL split orders spawned by a TW compensation leg (not just the first one)!
            comp_orders = self.db.find_orders_by_comp_id(comp_id) if comp_id else []
            if not comp_orders and comp_id:
                single_fb = self._find_existing_comp_order(comp_id)
                if single_fb is not None:
                    comp_orders = [single_fb]
            if comp is not None:
                live_comps.append(comp.model_dump())

            if comp_orders:
                for ord_rec in comp_orders:
                    st = ord_rec.status
                    if st == "filled":
                        filled_cnt += 1
                        leg_st = "filled"
                    elif st in ("pending_submit", "unknown", "needs_review"):
                        unknown_cnt += 1
                        leg_st = st
                    elif st == "rejected":
                        rejected_cnt += 1
                        leg_st = "rejected"
                    elif st == "expired":
                        cancelled_cnt += 1
                        leg_st = st
                    elif st == "cancelled":
                        if int(ord_rec.filled_quantity or 0) > 0:
                            partial_cancelled_cnt += 1
                            leg_st = "partially_filled_cancelled"
                        else:
                            cancelled_cnt += 1
                            leg_st = "cancelled"
                    elif st == "partially_filled":
                        leg_st = st
                        partial_cnt += 1
                    else:
                        submitted_cnt += 1
                        leg_st = st
                    leg_results.append(
                        {
                            "symbol": sym or ord_rec.symbol,
                            "action": act or ord_rec.action,
                            "quantity": int(ord_rec.quantity),
                            "limit_price": float(ord_rec.limit_price or lmt_p),
                            "fill_price": ord_rec.fill_price,
                            "status": leg_st,
                            "order": ord_rec.model_dump(),
                            "compensation_id": comp_id or None,
                            "compensation_status": comp.status if comp else None,
                            "message": (
                                comp.resolution_note
                                if (comp and comp.resolution_note and len(comp_orders) == 1)
                                else ord_rec.note
                            ),
                        }
                    )
            elif comp is not None:
                cst = comp.status
                if cst in ("queued", "resting_limit", "processing"):
                    active_queued_cnt += 1
                    leg_st = cst
                elif cst in ("cancelled_user", "cancelled_gap_chase", "expired_unfilled"):
                    cancelled_cnt += 1
                    leg_st = cst
                else:
                    skipped_cnt += 1
                    leg_st = cst
                leg_results.append(
                    {
                        "symbol": sym or comp.symbol,
                        "action": act or comp.action,
                        "quantity": int(comp.quantity),
                        "limit_price": lmt_p,
                        "fill_price": None,
                        "status": leg_st,
                        "order": None,
                        "compensation_id": comp_id,
                        "compensation_status": cst,
                        "message": comp.resolution_note or comp.reason,
                    }
                )
            else:
                cancelled_cnt += 1
                leg_results.append(
                    {
                        "symbol": sym,
                        "action": act,
                        "quantity": qty,
                        "limit_price": lmt_p,
                        "fill_price": None,
                        "status": "cancelled",
                        "order": None,
                        "compensation_id": comp_id or None,
                        "compensation_status": None,
                        "message": "原預約開盤補償單已不存在或已取消",
                    }
                )

        planned_cnt = len(leg_results)
        has_unknown = unknown_cnt > 0
        aborted_reason = (
            "unknown_order"
            if has_unknown
            else (
                "failed"
                if skipped_cnt > 0
                and active_queued_cnt == 0
                and filled_cnt == 0
                and submitted_cnt == 0 and partial_cnt == 0
                else ""
            )
        )
        retired = action == "REBALANCE" and (
            cached_res.get("aborted_reason") in ("cancelled", "rebalance_sell_failed")
            or any(c.get("status") == "cancelled_user" for c in live_comps)
        )
        mkt_next_open = "下次台股開盤" if self.market == "TW" else "下次美股開盤"
        if active_queued_cnt == planned_cnt and planned_cnt > 0:
            msg = (
                f"重送回放：自組 ETF {etf.ticker} 原預約籃子（共 {active_queued_cnt} 檔）"
                f"仍在開盤補償佇列中，預計於 {sched_tw or mkt_next_open} 執行。"
            )
        elif (
            active_queued_cnt == 0
            and filled_cnt == 0
            and submitted_cnt == 0 and partial_cnt == 0
            and unknown_cnt == 0
            and partial_cancelled_cnt == 0
        ):
            msg = (
                f"重送回放：自組 ETF {etf.ticker} 原預約籃子已無有效預約單"
                f"（取消 {cancelled_cnt}｜拒單 {rejected_cnt}｜失敗/中止 {skipped_cnt}），"
                f"目前不會於開盤執行；如需下單請建立新單。"
            )
        else:
            msg = (
                f"重送回放：自組 ETF {etf.ticker} 原預約籃子目前狀態 — "
                f"待開盤/待機 {active_queued_cnt}｜成交 {filled_cnt}｜已送出 {submitted_cnt}｜"
                f"部分成交仍掛單 {partial_cnt}｜"
                f"不明 {unknown_cnt}｜取消 {cancelled_cnt}｜拒單 {rejected_cnt}｜失敗/中止 {skipped_cnt}。"
            )

        fresh_etf = self.db.get_custom_etf_checked(etf.id) or etf
        return {
            "etf_id": etf.id,
            "ticker": etf.ticker,
            "action": action,
            "queued": active_queued_cnt > 0,
            "queued_count": active_queued_cnt,
            **(etf_execution.cancel_receipt(has_unknown, active_queued_cnt) if retired else {}),
            "etf_basket_id": basket_id or None,
            "scheduled_open_tw": sched_tw or None,
            "compensations": live_comps,
            "legs": leg_results,
            **etf_execution.quantities(leg_results),
            "planned_count": planned_cnt,
            "filled_count": filled_cnt,
            "submitted_count": submitted_cnt,
            "unknown_count": unknown_cnt,
            "rejected_count": rejected_cnt,
            "cancelled_count": cancelled_cnt,
            "partial_cancelled_count": partial_cancelled_cnt,
            "skipped_count": skipped_cnt,
            "unknown": has_unknown,
            "message": msg,
            "aborted_reason": aborted_reason,
            "broker_cash_usd": self.db.get_pools().broker_cash_usd,
            "etf": self._enrich_custom_etf(fresh_etf, quotes_map=quotes_map),
            "idempotent_replay": True,
        }

    def _resume_pending_baskets(self):
        for etf_id, key in self.db.pending_etf_resumes():
            try:
                self._resume_etf_basket(etf_id, key)
            except Exception:
                logger.exception("ETF continuation deferred for %s", etf_id)

    def _resume_etf_basket(self, etf_id, key, req=None):
        """Run only while holding the engine lock, after broker sync or on a same-key replay."""
        marker = "etf_resume:" + etf_id
        if not key or self.db.get_kv(marker) != key:
            return
        plan = self.db.get_idempotency_result(key)
        etf = self.db.get_custom_etf_checked(etf_id)
        if (not plan or not etf or plan.get("etf_id") != etf_id
                or plan.get("kind") not in ("custom_etf_trade", "custom_etf_trade_plan")):
            self.db.delete_kv(marker)
            return
        if req and plan.get("request_digest") != etf_execution.request_digest(req):
            raise spot_receipt.OrderConflict("本次交易條件與原籃子不同，未續送。請重新整理並核對原委託。")
        session = self.get_market_session()
        start = etf_execution.resume_index(self, etf, key, plan, session)
        if start is None:
            return
        self._assert_broker_ledger_match()
        self._invalidate_live_balance_cache()
        symbols = [c.symbol for c in etf.constituents]
        self.broker.prefetch_quotes(symbols)
        quotes = {symbol: self.broker.get_quote(symbol) for symbol in symbols}
        self._execute_immediate_etf_plan(etf, key, session, plan, quotes, start=start)

    def trade_custom_etf(
        self,
        etf_id: str,
        req: TradeCustomETFRequest,
        idempotency_key: Optional[str] = None,
    ) -> dict[str, Any]:
        """Directly trade a Custom Thematic ETF (`BUY`, `SELL`, or `REBALANCE`) with pre-lock quote fetch,
        collision-proof multi-leg idempotency, pre-submit kill/timeout gates, and complete abort reporting.
        """
        check_mutation_cancelled("trade_custom_etf_pre")
        eff_idem = (idempotency_key or req.idempotency_key or "").strip() or None
        # P3-1: Internal multi-leg key delimiter `|etf|` is impossible to collide with client keys!
        if eff_idem and "|" in eff_idem:
            raise ValueError("無效的 X-Idempotency-Key 格式（不可包含 '|' 字元）")

        # P2-9: Prefetch quotes BEFORE acquiring `_mutation_lock` so network stalls NEVER block fills/trailing stops!
        try:
            etf_pre = self.db.get_custom_etf_checked(etf_id)
        except CorruptRowError as cre:
            self._report_corrupt_custom_etfs(
                [{"etf_id": cre.row_id, "ticker": cre.label, "error": str(cre.cause)}]
            )
            raise ValueError(f"自組 ETF {etf_id} 帳本資料損毀，禁止交易，請先人工檢查資料庫") from cre
        if not etf_pre:
            raise ValueError("找不到該自組 ETF")

        pre_syms = [c.symbol for c in etf_pre.constituents]
        prefetched_quotes: dict[str, Quote] = {}
        if pre_syms:
            try:
                self.broker.prefetch_quotes(pre_syms)
            except Exception:
                logger.exception("Prefetch quotes failed before trade_custom_etf")
            for s in pre_syms:
                prefetched_quotes[s] = self.broker.get_quote(s)

        with self._mutation_lock("trade_custom_etf"):
            self._flush_unsent_rollbacks()
            try:
                etf = self.db.get_custom_etf_checked(etf_id)
            except CorruptRowError as cre:
                raise ValueError(f"自組 ETF {etf_id} 帳本資料損毀，禁止交易") from cre
            if not etf:
                raise ValueError("找不到該自組 ETF")

            # 1) Multi-leg idempotency replay check (live DB orders + saved plan take authority!)
            if eff_idem:
                self._resume_etf_basket(etf.id, eff_idem, req)
                existing_leg_orders = self.db.find_orders_by_idempotency_prefix(f"{eff_idem}|etf|")
                cached = self.db.get_idempotency_result(eff_idem)
                if existing_leg_orders:
                    if any(o.leg_type != "custom_etf" or o.bot_id != etf.id for o in existing_leg_orders):
                        raise ValueError(
                            "此下單請求識別碼已被其他自組 ETF 或委託使用，請重新送出下單請求"
                        )
                    cached_action = req.action
                    cached_abort = ""
                    saved_plan: Optional[list[dict[str, Any]]] = None
                    cached_legs: Optional[list[dict[str, Any]]] = None
                    is_completed = False
                    if cached and cached.get("kind") in ("custom_etf_trade", "custom_etf_trade_plan"):
                        if cached.get("etf_id") and cached.get("etf_id") != etf.id:
                            raise ValueError(
                                "此下單請求識別碼已被其他自組 ETF 使用，請重新送出下單請求"
                            )
                        is_completed = cached.get("kind") == "custom_etf_trade"
                        res_d = cached.get("result") if isinstance(cached.get("result"), dict) else {}
                        cached_action = str(res_d.get("action") or cached.get("action") or req.action)
                        cached_abort = str(res_d.get("aborted_reason") or "")
                        if isinstance(res_d.get("legs"), list):
                            cached_legs = res_d["legs"]
                        if isinstance(cached.get("planned_legs"), list):
                            saved_plan = cached["planned_legs"]
                    return self._build_custom_etf_trade_replay(
                        etf,
                        existing_leg_orders,
                        cached_action,
                        aborted_reason=cached_abort,
                        planned_legs_meta=saved_plan,
                        quotes_map=prefetched_quotes,
                        cached_legs_meta=cached_legs,
                        is_completed_trade=is_completed,
                    )
                if cached:
                    kind = cached.get("kind")
                    if kind == "custom_etf_trade_plan":
                        if cached.get("etf_id") != etf.id:
                            raise ValueError("此下單請求識別碼已被其他自組 ETF 使用，請勿重複沿用")
                        # Plan existed with zero saved leg orders -> leg 1 rolled back cleanly before broker; safe to proceed!
                    elif (
                        kind != "custom_etf_trade"
                        or not isinstance(cached.get("result"), dict)
                        or cached["result"].get("etf_id") != etf.id
                    ):
                        raise ValueError(
                            "此下單請求識別碼已被其他操作或自組 ETF 使用，請勿重複沿用"
                        )
                    else:
                        cached_res = cached["result"]
                        if cached_res.get("queued") or cached_res.get("etf_basket_id"):
                            return self._build_custom_etf_queued_replay(
                                etf, cached_res, quotes_map=prefetched_quotes
                            )
                        return {**cached_res, "idempotent_replay": True}

            # 2) Pre-flight safety gates
            settings = self.db.get_settings()
            if self.is_kill_switch_active(settings):
                raise _KillSwitchBlockedOrder("全域急停（Kill Switch）已開啟，請先解除急停再交易自組 ETF")
            self._assert_broker_ledger_match()
            etf_eff_tif: TifType = self._normalize_tif_for_market(req.tif)
            session = self.get_market_session()
            will_queue = bool(req.queue_for_open or self._must_queue_for_rth(session)
                              or (self.market == "TW" and etf_eff_tif in ("IOC", "FOK") and session.is_preopen_auction))
            if not will_queue and not self._is_paper_broker() and not self.broker.is_healthy():
                raise ValueError(
                    f"券商連線異常或降級（{self.broker.get_status().message}），暫時禁止交易自組 ETF"
                )

            open_etf_orders = self._get_etf_reserved_orders(etf.id)
            active_etf_comps = self._get_etf_active_compensations(etf.id)
            flags = self._etf_order_flags(etf.id, open_etf_orders)
            if flags["has_pending_resume"] and (req.action != "SELL" or flags["has_unclear_orders"]):
                raise spot_receipt.OrderConflict("前一筆籃子仍在核對中，請先確認原委託，勿重複送單。")
            if req.action == "REBALANCE" and (open_etf_orders or active_etf_comps):
                raise ValueError(
                    f"自組 ETF {etf.ticker} 尚有 {len(open_etf_orders)} 筆在途委託或 {len(active_etf_comps)} 筆預約開盤補償單，請先取消或待結案後再執行再平衡"
                )
            if req.action == "SELL" and (
                flags["has_unclear_orders"]
                or any(c.action == "BUY" or c.status == "processing" for c in active_etf_comps)
            ):
                raise ValueError(
                    f"自組 ETF {etf.ticker} 尚有待核對委託、預約買進或送單處理中的補償單，請先取消或待結案後再執行賣出"
                )
            if req.action == "BUY" and (
                any(o.status in ("pending_submit", "unknown", "needs_review") for o in open_etf_orders)
                or any(c.status == "processing" for c in active_etf_comps)
            ):
                raise ValueError(
                    f"自組 ETF {etf.ticker} 尚有狀態不明、待核對委託或處理中補償單，請先結案後再加碼"
                )

            # 3) Plan legs using pre-lock quotes & verify quotes + live anti-default buying power
            plan = self._plan_custom_etf_legs(
                etf,
                req,
                prefetched_quotes=prefetched_quotes,
                force_refresh_broker=(req.action in ("BUY", "REBALANCE")),
            )
            untradable_syms = etf_execution.missing_quotes(
                plan["legs"], paper=self._is_paper_broker(), action=req.action)
            if untradable_syms:
                raise ValueError(
                    f"成分股 {', '.join(untradable_syms)} 無法取得有效真實報價或標的暫停交易，禁止預約下單"
                    if will_queue
                    else f"成分股 {', '.join(untradable_syms)} 即時報價無法取得或已過期，禁止送單"
                )
            exec_legs = [r for r in plan["legs"] if r["planned_shares"] > 0 and r["action"] in ("BUY", "SELL")]
            if not exec_legs:
                if req.action == "BUY":
                    raise ValueError("投入金額不足以買進任何 1 股成分股，請提高投入金額")
                if req.action == "SELL":
                    raise ValueError(
                        "目前沒有可賣出的成分股持股（今日買進股數依 T+1 規定次一交易日 08:30 起可賣）"
                        if self.market == "TW"
                        else "目前沒有可賣出的成分股持股"
                    )
                raise ValueError("目前各成分股權重偏差均未達 1 股，無需再平衡")

            basket_reserve = plan["buy_cash_reserve_usd"] or 0.0
            if not plan["sufficient_funds"]:
                block_msg = (
                    plan.get("anti_default_block_reason")
                    or (plan["warnings"][-1] if plan["warnings"] else f"交割戶自由可用{'台幣' if self.currency == 'TWD' else '美元'}不足，無法執行此自組 ETF 交易")
                )
                if plan.get("anti_default_block_code"):
                    self._emit_buy_cash_blocked_throttled(
                        etf.ticker,
                        str(block_msg),
                        str(plan.get("anti_default_block_code")),
                        required_net_usd=basket_reserve,
                    )
                raise ValueError(str(block_msg))

            # P2-5 & R2-3: If any constituent lacked a base_price, do a FULL chain-linked rebase together so NAV NEVER jumps!
            if any(float(etf.base_prices.get(c.symbol) or 0.0) <= 0 for c in etf.constituents):
                for c in etf.constituents:
                    if c.symbol not in prefetched_quotes:
                        prefetched_quotes[c.symbol] = self.broker.get_quote(c.symbol)
                if self._rebase_custom_etf_nav(etf, prefetched_quotes, require_all_quotes=False):
                    self.db.save_custom_etf(etf)

            # 3b) Off-Hours RTH Open Compensation Queueing (atomic multi-leg persistence with SELL-before-BUY FIFO!)
            if will_queue:
                check_mutation_cancelled("trade_custom_etf_queue")
                if self.is_kill_switch_active():
                    raise _KillSwitchBlockedOrder("全域急停（Kill Switch）已開啟，已中止預約開盤補償")
                basket_id = f"etfbask-{uuid.uuid4().hex[:8]}"
                eff_slip = float(plan["slippage_limit_pct"])
                base_dt = datetime.now(timezone.utc)
                comp_items: list[QueuedCompensationOrder] = []
                queued_leg_results: list[dict[str, Any]] = []
                act_zh_map = {"BUY": "買進", "SELL": "賣出", "REBALANCE": "再平衡"}
                act_zh = act_zh_map.get(req.action, req.action)
                target = target_trading_date_for_session(session, self.market) or None
                scheduled_open = (spot_receipt.tw_scheduled_open(
                    session.et_date_str, target, spot_receipt.tw_open_time("LMT", etf_eff_tif))
                    if self.market == "TW" else session.next_rth_exec_tw)
                for seq_i, lg in enumerate(exec_legs):
                    sym = str(lg["symbol"]).upper().strip()
                    act: Literal["BUY", "SELL"] = "BUY" if str(lg["action"]).upper() == "BUY" else "SELL"
                    qty = int(lg["planned_shares"])
                    ref_p = float(lg["current_price"])
                    lmt_p = float(lg["limit_price"])
                    reserve_usd = lg["buy_cash_reserve_usd"] or 0.0
                    # Strictly monotonic created_at (+1ms per leg) & zero-padded ID ensures SELL runs before BUY in FIFO!
                    leg_created = (base_dt + timedelta(milliseconds=seq_i)).isoformat()
                    comp_id = f"comp-{basket_id}-{seq_i + 1:02d}"
                    comp_reason = (
                        f"自組ETF {etf.ticker} {act_zh}預約開盤補償（{scheduled_open}）"
                        + (
                            f"｜送單時價格高於原價 +{settings.max_buy_gap_chase_pct:g}% 則以上限價掛限價單等回落（不追高、不取消，未成交每個交易日續掛）"
                            if act == "BUY"
                            else f"｜送單時價格低於原價 -{settings.max_sell_gap_drop_pct:g}% 則以底價掛限價單等反彈（不殺低、不取消，未成交每個交易日續掛）"
                        )
                    )
                    comp = QueuedCompensationOrder(
                        id=comp_id,
                        intent_id=f"{eff_idem}|leg:{seq_i + 1:02d}" if eff_idem else None,
                        source="custom_etf",
                        bot_id=etf.id,
                        bot_name=f"自組ETF {etf.ticker}",
                        symbol=sym,
                        action=act,
                        order_type="LMT",
                        leg_type="custom_etf",
                        leg_index=int(lg["leg_index"]),
                        etf_basket_id=basket_id,
                        etf_trade_action=req.action,
                        quantity=qty,
                        budget_cap_usd=round(reserve_usd, 2) if act == "BUY" else 0.0,
                        basket_budget_usd=(plan.get("budget_usd") or basket_reserve) if act == "BUY" else None,
                        original_trigger_price=round(ref_p, 2),
                        max_chase_pct=settings.max_buy_gap_chase_pct,
                        max_drop_pct=settings.max_sell_gap_drop_pct,
                        slippage_limit_pct=eff_slip,
                        tif=req.tif,
                        execution_mode="full_auto",
                        reason=comp_reason,
                        note=req.note.strip(),
                        queued_session=session.session,
                        scheduled_open_tw=scheduled_open,
                        target_et_date=target,
                        created_at=leg_created,
                    )
                    comp_items.append(comp)
                    queued_leg_results.append(
                        {
                            "symbol": sym,
                            "action": act,
                            "quantity": qty,
                            "limit_price": lmt_p,
                            "fill_price": None,
                            "status": "queued",
                            "order": None,
                            "compensation_id": comp_id,
                            "message": comp_reason,
                        }
                    )

                # Save all legs + idempotency in ONE atomic SQLite transaction (never half-queued!)
                with self.db.atomic():
                    if req.action == "SELL":
                        self._retire_pending_resume(etf.id)
                    for c_item in comp_items:
                        self.db.save_compensation_order(c_item)
                    fresh_etf_q = self.db.get_custom_etf_checked(etf.id) or etf
                    q_payload: dict[str, Any] = {
                        "event": "custom_etf_queued",
                        "etf_id": etf.id,
                        "ticker": etf.ticker,
                        "action": req.action,
                        "queued": True,
                        "queued_count": len(comp_items),
                        "etf_basket_id": basket_id,
                        "scheduled_open_tw": scheduled_open,
                        "compensations": [c.model_dump() for c in comp_items],
                        "legs": queued_leg_results,
                        **etf_execution.quantities(queued_leg_results),
                        "planned_count": len(comp_items),
                        "filled_count": 0,
                        "submitted_count": 0,
                        "unknown_count": 0,
                        "rejected_count": 0,
                        "cancelled_count": 0,
                        "partial_cancelled_count": 0,
                        "skipped_count": 0,
                        "unknown": False,
                        "message": (
                            (
                                f"已將自組 ETF {etf.ticker} {act_zh}（共 {len(comp_items)} 檔成分股）排入台股預約佇列，"
                                + (f"預計於 {scheduled_open} 起依盤中價格送出 {etf_eff_tif} 整張限價單。"
                                   if etf_eff_tif in ("IOC", "FOK") else
                                   f"預計於 {scheduled_open} 起依今日參考價重定限價，以 ROD 限價單掛出參與盤前集合競價（未成交每個交易日續掛）。")
                                if self.market == "TW"
                                else f"已將自組 ETF {etf.ticker} {act_zh}（共 {len(comp_items)} 檔成分股）排入開盤補償佇列，"
                                f"預計於 {session.next_rth_exec_tw} 美股正規盤開盤（含防插針緩衝）後依實際開盤價自動重定限價執行。"
                            )
                        ),
                        "aborted_reason": "",
                        "broker_cash_usd": self.db.get_pools().broker_cash_usd,
                        "etf": self._enrich_custom_etf(fresh_etf_q, quotes_map=prefetched_quotes),
                    }
                    if eff_idem:
                        self.db.save_idempotency_result(
                            eff_idem,
                            {
                                "kind": "custom_etf_trade",
                                "etf_id": etf.id,
                                "action": req.action,
                                "result": q_payload,
                            },
                        )
                self._emit("custom_etf_queued", q_payload)
                return q_payload

            # Expand TW legs using minimum-cost Common / IntradayOdd decomposition so every exchange order is atomic & lowest-fee!
            if self.market == "TW":
                expanded_exec_legs: list[dict[str, Any]] = []
                for lg in exec_legs:
                    sym_l = str(lg["symbol"]).upper().strip()
                    act_l = str(lg["action"]).upper().strip()
                    qty_l = int(lg["planned_shares"])
                    lmt_l = float(lg["limit_price"])
                    tw_plan_l = self._optimize_tw_legs(
                        act_l, qty_l, lmt_l, sym_l, order_type="LMT", tif=etf_eff_tif
                    )
                    sub_lgs = tw_plan_l.get("legs") or [{"quantity": qty_l}]
                    if len(sub_lgs) == 1:
                        expanded_exec_legs.append(lg)
                    else:
                        for sub_i, sub in enumerate(sub_lgs):
                            expanded_exec_legs.append(
                                {
                                    **lg,
                                    "planned_shares": int(sub["quantity"]),
                                    "_tw_sub_idx": sub_i,
                                    "_tw_sub_total": len(sub_lgs),
                                    "_tw_order_lot": sub.get("order_lot"),
                                }
                            )
                exec_legs = expanded_exec_legs

            holdings = {c.symbol: c.shares for c in etf.constituents}
            planned_legs_meta = [
                {
                    "symbol": str(lg["symbol"]).upper().strip(),
                    "action": str(lg["action"]).upper().strip(),
                    "sub_leg_idx": int(lg.get("_tw_sub_idx", 0)),
                    "split": "_tw_sub_idx" in lg,
                    "leg_index": int(lg["leg_index"]),
                    "held_before": holdings[lg["symbol"]],
                    "quantity": int(lg["planned_shares"]),
                    "limit_price": float(lg["limit_price"]),
                }
                for lg in exec_legs
            ]
            data = dict(kind="custom_etf_trade_plan", etf_id=etf.id, action=req.action,
                        planned_legs=planned_legs_meta, session_date=session.et_date_str, tif=etf_eff_tif,
                        request_digest=etf_execution.request_digest(req), resume_from=1, waiting=None,
                        fingerprint=etf_execution.fingerprint(self, etf, planned_legs_meta, session, etf_eff_tif))
            return self._execute_immediate_etf_plan(etf, eff_idem, session, data, prefetched_quotes, req.note.strip())

    def _execute_immediate_etf_plan(self, etf, eff_idem, session, data, prefetched_quotes, note="", *, start=0):
        # Both initial and resumed orders go through the same cash, inventory and durable dispatch gates.
        exec_legs = data["planned_legs"]
        planned_count = len(exec_legs)
        action = data["action"]
        etf_eff_tif = data["tif"]
        marker = "etf_resume:" + etf.id
        plan_persisted = bool(start)
        resume_from = planned_count

        # 4) Execute legs sequentially (SELL before BUY on REBALANCE!)
        leg_results: list[dict[str, Any]] = []
        filled_cnt = 0
        submitted_cnt = 0
        unknown_cnt = 0
        rejected_cnt = 0
        skipped_cnt = 0
        aborted_reason = ""
        touched_broker_any = False

        def _append_remaining_skipped(start_idx: int, status_code: str, msg_text: str) -> None:
            nonlocal skipped_cnt, resume_from
            if start_idx > 0 and not skipped_cnt and (
                    aborted_reason in ("unknown_order", "broker_unhealthy") or status_code == "skipped_insufficient_cash"):
                resume_from = start_idx
            for rem_leg in exec_legs[start_idx:]:
                skipped_cnt += 1
                leg_results.append(
                    {
                        "symbol": str(rem_leg["symbol"]).upper().strip(),
                        "action": str(rem_leg["action"]).upper().strip(),
                        "sub_leg_idx": int(rem_leg["sub_leg_idx"]),
                        "quantity": int(rem_leg["quantity"]),
                        "limit_price": float(rem_leg["limit_price"]),
                        "fill_price": None,
                        "status": status_code,
                        "order": None,
                        "message": msg_text,
                    }
                )

        def _stop_for_cash(index, code, message):
            nonlocal aborted_reason
            if (self.market == "US" and code == "insufficient_cash" and (not index or skipped_cnt)):
                return False
            if self.market == "TW" or code != "insufficient_cash":
                aborted_reason = code
            _append_remaining_skipped(index, "skipped_insufficient_cash", message)
            return True

        for loop_i, leg in enumerate(exec_legs[start:], start):
            sym = str(leg["symbol"]).upper().strip()
            act = str(leg["action"]).upper().strip()
            qty = int(leg["quantity"])
            lmt = float(leg["limit_price"])
            leg_idx = int(leg["leg_index"])

            # Per-leg safety re-checks BEFORE creating pending_submit order
            try:
                check_mutation_cancelled(f"custom_etf_leg_{sym}")
            except MutationCancelledError:
                aborted_reason = "timeout"
                if not touched_broker_any:
                    raise
                _append_remaining_skipped(loop_i, "skipped_timeout", "HTTP 請求逾時，已中止剩餘成分股下單")
                break

            if self.is_kill_switch_active():
                aborted_reason = "kill_switch"
                _append_remaining_skipped(loop_i, "skipped_kill_switch", "急停啟動，已中止剩餘成分股下單")
                break

            if not self._is_paper_broker() and not self.broker.is_healthy():
                aborted_reason = "broker_unhealthy"
                _append_remaining_skipped(
                    loop_i, "skipped_broker_unhealthy", "券商連線異常，已中止剩餘成分股下單"
                )
                break

            etf = self.db.get_custom_etf_checked(etf.id) or etf
            if start:
                current = self.get_market_session()
                quote = prefetched_quotes.get(sym)
                if (not current.can_execute_rth_now or not quote or
                        etf_execution.fingerprint(self, etf, exec_legs, current, etf_eff_tif) != data["fingerprint"]
                        or self.db.find_order_by_idempotency_key(etf_execution.leg_key(eff_idem, leg))):
                    break
                if self.market == "TW" and current.is_preopen_auction:
                    if (etf_eff_tif != "ROD" or quote.is_halted or
                            (not self._is_paper_broker() and not self.broker.get_reference_price(sym))):
                        break
                elif not self._is_quote_tradable(quote, require_rth_ready=True):
                    break
            etf_tw_lot: Optional[Literal["Common", "IntradayOdd"]] = (
                ("IntradayOdd" if qty < 1000 else "Common") if self.market == "TW" else None
            )
            if act == "BUY":
                _, _, other_open_buy_gross = self._get_buy_reservations()
                est_fees = self._calc_fees(
                    act,
                    qty,
                    lmt,
                    extra_monthly_vol_usd=other_open_buy_gross,
                    symbol=sym,
                    order_type="LMT",
                    tif=etf_eff_tif,
                    actual_order_lot=etf_tw_lot,
                )
                leg_gate = self._evaluate_buy_cash_gate(
                    est_fees.buy_cash_reserve_net,
                    candidate_gross_usd=est_fees.gross_order_value_usd,
                    symbol=sym,
                    notify_on_block=True,
                    reserve_active_bots=True,
                )
                if not leg_gate["allowed"]:
                    if start:
                        break
                    b_code = str(leg_gate.get("block_code") or "insufficient_cash")
                    b_reason = str(leg_gate.get("reason") or ("自由台幣不足" if self.currency == "TWD" else "自由美元不足"))
                    if _stop_for_cash(loop_i, b_code, b_reason):
                        break
                    skipped_cnt += 1
                    leg_results.append(
                        {
                            "symbol": sym,
                            "action": act,
                            "sub_leg_idx": int(leg["sub_leg_idx"]),
                            "quantity": qty,
                            "limit_price": lmt,
                            "fill_price": None,
                            "status": "skipped_insufficient_cash",
                            "order": None,
                            "message": b_reason,
                        }
                    )
                    continue
            else:
                est_fees = self._calc_fees(
                    act,
                    qty,
                    lmt,
                    symbol=sym,
                    order_type="LMT",
                    tif=etf_eff_tif,
                    actual_order_lot=etf_tw_lot,
                )
                live_free_sh = self._get_free_etf_sell_shares(etf, sym)
                if live_free_sh < qty:
                    if start:
                        break
                    if action == "REBALANCE":
                        aborted_reason = "rebalance_sell_failed"
                        _append_remaining_skipped(loop_i, "cancelled", "再平衡可賣股數不足，未續送買單")
                        break
                    skipped_cnt += 1
                    leg_results.append(
                        {
                            "symbol": sym,
                            "action": act,
                            "sub_leg_idx": int(leg["sub_leg_idx"]),
                            "quantity": qty,
                            "limit_price": lmt,
                            "fill_price": None,
                            "status": "skipped_insufficient_shares",
                            "order": None,
                            "message": f"可賣股數不足（欲賣 {qty} 股，可賣 {live_free_sh} 股）",
                        }
                    )
                    continue

            now = utc_now_iso()
            leg_idem = etf_execution.leg_key(eff_idem, leg) if eff_idem else None
            note_prefix = (
                f"自組ETF {etf.ticker} {'買進' if act == 'BUY' else '賣出'}"
                + ("(再平衡)" if action == "REBALANCE" else "")
            )
            if start:
                note_prefix = f"自組ETF {etf.ticker} | 已核對先前委託，續送原計畫"
            order = OrderRecord(
                id=f"ord-{uuid.uuid4().hex[:8]}",
                broker_order_id="",
                broker_type=self.broker.broker_type,
                bot_id=etf.id,
                bot_name=f"自組ETF {etf.ticker}",
                leg_type="custom_etf",
                leg_index=leg_idx,
                idempotency_key=leg_idem,
                symbol=sym,
                action=act,  # type: ignore[arg-type]
                order_type="LMT",
                tif=etf_eff_tif,
                quantity=qty,
                filled_quantity=0,
                cum_filled_value_usd=0.0,
                booked_fee_usd=0.0,
                limit_price=lmt,
                fill_price=None,
                notional_usd=est_fees.gross_order_value_usd,
                fee_usd=est_fees.total_fees_usd,
                status="pending_submit",
                submitted_et_date=session.et_date_str,
                effective_et_date=self._effective_order_date_for_session(session),
                note=(f"{note_prefix} | {note}" if note else note_prefix),
                created_at=now,
                updated_at=now,
            )
            with self.db.atomic():
                if action == "SELL" and not plan_persisted:
                    self._retire_pending_resume(etf.id)
                self.db.save_order(order)
                if eff_idem and not plan_persisted:
                    self.db.save_idempotency_result(eff_idem, data)
                    if session.can_execute_rth_now and planned_count > 1:
                        self.db.set_kv(marker, eff_idem)
                    plan_persisted = True

            try:
                res = self._submit_order(
                    BrokerOrderRequest(
                        symbol=sym,
                        action=act,  # type: ignore[arg-type]
                        quantity=qty,
                        limit_price=lmt,
                        order_type="LMT",
                        tif=etf_eff_tif,
                    ),
                    order_id=order.id,
                )
                unconfirmed = etf_execution.record_placement(self, order, res)
            except _KillSwitchBlockedOrder:
                self._rollback_unsent_order(order.id)
                aborted_reason = "kill_switch"
                _append_remaining_skipped(
                    loop_i, "skipped_kill_switch", "送單前急停閘門攔截，已中止剩餘成分股下單"
                )
                break
            except _InsufficientFundsBlockedOrder as exc:
                self._rollback_unsent_order(order.id)
                if start:
                    break
                if _stop_for_cash(loop_i, exc.block_code, str(exc)):
                    break
                skipped_cnt += 1
                leg_results.append(
                    {
                        "symbol": sym,
                        "action": act,
                        "quantity": qty,
                        "limit_price": lmt,
                        "fill_price": None,
                        "status": "skipped_insufficient_cash",
                        "order": None,
                        "message": str(exc),
                    }
                )
                continue
            except MutationCancelledError:
                self._rollback_unsent_order(order.id)
                aborted_reason = "timeout"
                if not touched_broker_any:
                    raise
                _append_remaining_skipped(
                    loop_i, "skipped_timeout", "HTTP 請求逾時中止，已停止剩餘成分股下單"
                )
                break

            touched_broker_any = True
            now_after = utc_now_iso()
            bid = (res.broker_order_id or "").strip()
            if action == "REBALANCE" and (failure := etf_execution.initial_sell_failure(self, order, res)):
                order.status, order.broker_order_id = failure, bid
                order.updated_at = now_after
                order.note = f"{note_prefix} | 再平衡賣單零成交終止，未續送買單"
                aborted_reason = "rebalance_sell_failed"
                with self.db.atomic():
                    self.db.save_order(order)
                    if eff_idem and self.db.get_kv(marker) == eff_idem:
                        self._retire_pending_resume(etf.id, aborted_reason, quotes_map=prefetched_quotes)
                        return self.db.get_idempotency_result(eff_idem)["result"]
                rejected_cnt += int(failure == "rejected")
                leg_results.append(dict(**leg, status=failure, order=order.model_dump(),
                                        message=order.note, fill_price=None))
                _append_remaining_skipped(loop_i + 1, "cancelled", order.note)
                break
            is_ambig = res.status == "unknown" or (
                res.status in ("submitted", "filled") and not bid
            )

            if is_ambig or unconfirmed:
                order.status = "unknown"
                order.broker_order_id = bid
                order.updated_at = now_after
                order.note = f"{note_prefix} | {res.message or '回應狀態不明'}"
                self.db.save_order(order)
                unknown_cnt += 1
                aborted_reason = "unknown_order"
                ev_u = {
                    "event": "order_unknown",
                    "order": order.model_dump(),
                    "reason": res.message or f"自組 ETF {etf.ticker} 成分股 {sym} 回應不明，已停止後續成分股下單",
                }
                self._emit("order_unknown", ev_u)
                self._push_notifications([ev_u])
                leg_results.append(
                    {
                        "symbol": sym,
                        "action": act,
                        "quantity": qty,
                        "limit_price": lmt,
                        "fill_price": None,
                        "status": "unknown",
                        "order": order.model_dump(),
                        "message": order.note,
                    }
                )
                _append_remaining_skipped(
                    loop_i + 1, "skipped_unknown_order", "前一成分股狀態不明，已中止剩餘下單"
                )
                break

            if res.status == "rejected":
                order.status = "rejected"
                order.reject_category = classify_rejection(res.message or "", getattr(res, "error_code", ""))
                order.broker_order_id = bid or f"REJ-{uuid.uuid4().hex[:6]}"
                order.updated_at = now_after
                order.note = f"{note_prefix} | {res.message or '券商拒單'}"
                self.db.save_order(order)
                rejected_cnt += 1
                leg_results.append(
                    {
                        "symbol": sym,
                        "action": act,
                        "quantity": qty,
                        "limit_price": lmt,
                        "fill_price": None,
                        "status": "rejected",
                        "order": order.model_dump(),
                        "message": res.message or "券商拒絕委託",
                    }
                )
                continue

            fill_p = res.fill_price or lmt
            fees = self._calc_fees(
                act,
                qty,
                fill_p,
                exclude_order_id=order.id,
                symbol=sym,
                order_type="LMT",
                tif=etf_eff_tif,
                actual_order_lot=etf_tw_lot,
            )
            etf_cur_sym = "NT$" if self.currency == "TWD" else "$"
            note_full = (
                f"{note_prefix} | 手續費 {etf_cur_sym}{fees.commission_usd:.2f}"
                + (f" + 證交稅 {etf_cur_sym}{fees.tax_usd:.2f}" if fees.tax_usd > 0 else "")
                + (f" + TAF {self._cur()}{fees.taf_fee_usd:.2f}" if fees.taf_fee_usd > 0 else "")
                + (f" + SEC {self._cur()}{fees.sec_fee_usd:.2f}" if fees.sec_fee_usd > 0 else "")
                + f" | {'實扣' if act == 'BUY' else '實拿'} {etf_cur_sym}{fees.net_settlement_usd:,.2f}"
                + (f" | {note}" if note else "")
            )

            if res.status == "submitted":
                order.broker_order_id = bid
                order.status = "submitted"
                order.notional_usd = fees.gross_order_value_usd
                order.fee_usd = fees.total_fees_usd
                order.note = note_full
                order.updated_at = now_after
                self.db.save_order(order)
                submitted_cnt += 1
                self._emit("order_submitted", {"order": order.model_dump(), "fees": fees.model_dump()})
                leg_results.append(
                    {
                        "symbol": sym,
                        "action": act,
                        "quantity": qty,
                        "limit_price": lmt,
                        "fill_price": None,
                        "status": "submitted",
                        "order": order.model_dump(),
                        "message": note_full,
                    }
                )
                continue

            # Synchronous fill (Paper) -> single BEGIN IMMEDIATE atomic transaction!
            with self.db.atomic():
                etf_cur = self.db.get_custom_etf_checked(etf.id) or etf
                order.broker_order_id = bid
                order.status = "filled"
                order.filled_quantity = qty
                order.cum_filled_value_usd = ledger_number(fill_p, qty, 1, 4)
                order.fill_price = fill_p
                order.notional_usd = fees.gross_order_value_usd
                order.fee_usd = fees.total_fees_usd
                order.booked_fee_usd = fees.total_fees_usd
                order.note = note_full
                order.updated_at = now_after
                self.db.save_order(order)
                self.db.require_new_order_fill(
                    order_id=order.id,
                    broker_order_id=bid,
                    symbol=sym,
                    action=act,
                    delta_qty=qty,
                    cum_filled_qty=qty,
                    fill_price=fill_p,
                    notional_usd=fees.gross_order_value_usd,
                    fee_usd=fees.total_fees_usd,
                    created_at=now_after,
                    time_verified=False,
                )
                self._apply_custom_etf_fill(
                    etf_cur,
                    order,
                    qty,
                    fill_p,
                    delta_gross_usd=fees.gross_order_value_usd,
                    delta_fee_usd=fees.total_fees_usd,
                )
            filled_cnt += 1
            leg_results.append(
                {
                    "symbol": sym,
                    "action": act,
                    "quantity": qty,
                    "limit_price": lmt,
                    "fill_price": fill_p,
                    "status": "filled",
                    "order": order.model_dump(),
                    "message": note_full,
                }
            )

        # 5) Finalize basket result & idempotency persistence
        if start:
            sent = filled_cnt + submitted_cnt + rejected_cnt + unknown_cnt
            if not sent:
                return
            cursor = start + sent
            done = cursor == planned_count
            reason = "" if done else ("unknown_order" if unknown_cnt else "resume_pending")
            existing = self.db.find_orders_by_idempotency_prefix(eff_idem + "|etf|")
            result = self._build_custom_etf_trade_replay(
                etf, existing, action, reason, exec_legs, prefetched_quotes,
                is_completed_trade=True, reject_empty=False)
            result.pop("idempotent_replay", None)
            result["event"] = "custom_etf_traded"
            result["etf"]["has_pending_resume"] = not done
            data.update(kind="custom_etf_trade", result=result, resume_from=cursor,
                        waiting=order.id if unknown_cnt else None)
            with self.db.atomic():
                self.db.save_idempotency_result(eff_idem, data)
                if done:
                    self.db.delete_kv(marker)
            self._emit("custom_etf_traded", result)
            self._push_notifications([result])
            return result

        if filled_cnt == 0 and submitted_cnt == 0 and unknown_cnt == 0 and aborted_reason != "rebalance_sell_failed":
            if plan_persisted:
                self.db.delete_kv(marker)
            if aborted_reason == "kill_switch":
                raise _KillSwitchBlockedOrder("緊急急停已啟動，已中止自組 ETF 籃子送單")
            if rejected_cnt > 0:
                rej_msgs = "；".join(
                    f"{r['symbol']}:{r['message']}" for r in leg_results if r["status"] == "rejected"
                )
                raise ValueError(f"所有成分股委託皆遭券商拒單（{rej_msgs}）")
            # P3-3: Surface the real anti-default / skip reason instead of a generic placeholder!
            first_cash_msg = next(
                (
                    str(r.get("message") or "")
                    for r in leg_results
                    if r.get("status") == "skipped_insufficient_cash" and r.get("message")
                ),
                "",
            )
            if first_cash_msg:
                raise ValueError(first_cash_msg)
            raise ValueError("未能送出任何成分股委託，請檢查可用資金、可賣股數與券商連線狀態")

        # R2 P2-C: Clear ETF ticker's blocked requirement after any successful BUY basket submission!
        if action in ("BUY", "REBALANCE") and (filled_cnt + submitted_cnt) > 0 and self._has_cash_block_state():
            etf_rec_gate = self._evaluate_buy_cash_gate(
                0.0, force_refresh_broker=False, notify_on_block=False, read_only=True
            )
            self._maybe_emit_buy_cash_recovered(etf_rec_gate, symbol=etf.ticker)

        fresh_etf = self.db.get_custom_etf_checked(etf.id) or etf
        has_unknown = unknown_cnt > 0
        msg = self._format_etf_basket_message(
            etf.ticker, planned_count, unknown_cnt, skipped_cnt, aborted_reason
        )
        result_payload = {
            "event": "custom_etf_traded",
            "etf_id": etf.id,
            "ticker": etf.ticker,
            "action": action,
            "legs": leg_results,
            **etf_execution.quantities(leg_results),
            "planned_count": planned_count,
            "filled_count": filled_cnt,
            "submitted_count": submitted_cnt,
            "unknown_count": unknown_cnt,
            "rejected_count": rejected_cnt,
            "cancelled_count": 0,
            "partial_cancelled_count": 0,
            "skipped_count": skipped_cnt,
            "unknown": has_unknown,
            "message": msg,
            "aborted_reason": aborted_reason,
            "broker_cash_usd": self.db.get_pools().broker_cash_usd,
            "etf": self._enrich_custom_etf(fresh_etf, quotes_map=prefetched_quotes),
        }
        if aborted_reason == "rebalance_sell_failed":
            result_payload.update(**etf_execution.cancel_receipt(has_unknown, 0), skipped_count=0,
                                  cancelled_count=sum(r["status"] == "cancelled" for r in leg_results))
        if eff_idem:
            pending = session.can_execute_rth_now and resume_from < planned_count
            result_payload["etf"]["has_pending_resume"] = pending
            if pending:
                data["resume_from"] = resume_from
                data["waiting"] = leg_results[resume_from - 1]["order"]["id"] if unknown_cnt else None
                result_payload["message"] = "部分成分股尚未送出。系統會在本交易時段核對委託及圈存，確認安全後自動續送，切勿重複送單。"
            data.update(kind="custom_etf_trade", result=result_payload)
            with self.db.atomic():
                self.db.save_idempotency_result(eff_idem, data)
                if pending:
                    self.db.set_kv(marker, eff_idem)
                else:
                    self.db.delete_kv(marker)
        self._emit("custom_etf_traded", result_payload)
        return result_payload

    # ---------- Dashboard Snapshot ----------

    def get_dashboard_snapshot(self) -> dict[str, Any]:
        settings = self.db.get_settings()
        # P3-10 / P3-11: Read pools, bots, manual_positions & custom_etfs inside ONE SQLite snapshot tx,
        # safely isolating corrupt manual_positions rows so switching to live NEVER crashes with 500!
        (
            pools,
            bots,
            corrupt_bots,
            manual_positions,
            corrupt_manual,
            custom_etfs,
            corrupt_etfs,
        ) = self.db.get_portfolio_valuation_snapshot(fail_on_corrupt_bot_or_manual=False)
        if corrupt_bots:
            self._report_corrupt_bots(corrupt_bots)
        if corrupt_etfs:
            self._report_corrupt_custom_etfs(corrupt_etfs)
            logger.critical(
                "Corrupt custom_etfs rows skipped in dashboard snapshot: %s",
                [c.get("etf_id") for c in corrupt_etfs],
            )
        if corrupt_manual:
            self._report_corrupt_manual_positions(corrupt_manual)
            logger.critical(
                "Corrupt manual_positions rows skipped in dashboard snapshot: %s",
                [c.get("symbol") for c in corrupt_manual],
            )
        monthly_vol = self.db.get_monthly_traded_volume_usd()
        manual_realized_pnl = self.db.get_total_manual_realized_pnl_usd()
        archived_etf_realized_pnl = self.db.get_archived_custom_etf_realized_pnl_usd()

        # Batch prefetch quotes in live/sim modes to avoid rate limits
        etfs_by_id = {e.id: e for e in custom_etfs}
        all_syms = list(
            {s for b in bots for s in self._bot_market_symbols(b, etfs_by_id)}
            | {mp.symbol for mp in manual_positions}
            | {c.symbol for e in custom_etfs for c in e.constituents}
        )
        if all_syms:
            self.broker.prefetch_quotes(all_syms)

        enriched_bots: list[dict[str, Any]] = []
        enriched_manual: list[dict[str, Any]] = []
        enriched_custom_etfs: list[dict[str, Any]] = []
        wide_grid_market_value = 0.0
        core_stock_market_value = 0.0
        manual_market_value = 0.0
        custom_etf_market_value = 0.0
        total_unrealized_pnl = 0.0
        total_realized_pnl = manual_realized_pnl + archived_etf_realized_pnl
        total_skimmed = 0.0

        staged_buy_reserved_usd = 0.0
        staged_orders_count = 0
        software_monitored_orders_count = 0
        valuation_uses_cost_fallback = False
        valuation_stale = False
        valuation_as_of: Optional[str] = None

        for b in bots:
            if b.custom_etf_id:
                d = self._enrich_etf_bot(b, etfs_by_id.get(b.custom_etf_id))
                valuation_uses_cost_fallback = d.pop("_cost_fallback") or valuation_uses_cost_fallback
                valuation_stale = d.pop("_stale") or valuation_stale
                ts_b = d.pop("_as_of")
                if ts_b and (valuation_as_of is None or ts_b < valuation_as_of):
                    valuation_as_of = ts_b
                if b.strategy_type == "wide_grid":
                    wide_grid_market_value += d["market_value_usd"]
                else:
                    core_stock_market_value += d["market_value_usd"]
                total_unrealized_pnl += d["unrealized_pnl_usd"]
                total_realized_pnl += b.realized_profit_usd
                total_skimmed += b.skimmed_profit_usd
                for leg_d in d["tranches"] + d["tp_tiers"]:
                    if leg_d["status"] in ("submitted", "cancel_pending", "unknown"):
                        staged_orders_count += 1
                    elif leg_d["status"] in ("waiting", "armed") and leg_d["planned_shares"] > 0 and not b.is_paused:
                        software_monitored_orders_count += 1
                enriched_bots.append(d)
                continue
            q = self.broker.get_quote(b.symbol)
            cost_val = round(b.total_shares * b.avg_cost, 2)
            val_q, val_is_stale = self._resolve_valuation_quote(b.symbol, q)
            no_live_quote = (not self._is_paper_broker()) and val_q is None
            if b.total_shares > 0 and no_live_quote:
                mv = cost_val
                valuation_uses_cost_fallback = True
            else:
                eff_q = val_q if val_q is not None else q
                mv = round(b.total_shares * eff_q.price, 2)
                if b.total_shares > 0 and not self._is_paper_broker():
                    if val_is_stale:
                        valuation_stale = True
                    ts_q = str(getattr(eff_q, "timestamp", "") or "").strip()
                    if ts_q and (valuation_as_of is None or ts_q < valuation_as_of):
                        valuation_as_of = ts_q
            unrealized = round(mv - cost_val, 2) if b.total_shares > 0 else 0.0
            unrealized_pct = round((unrealized / cost_val) * 100.0, 2) if cost_val > 0 else 0.0

            if b.strategy_type == "wide_grid":
                wide_grid_market_value += mv
            else:
                core_stock_market_value += mv

            total_unrealized_pnl += unrealized
            total_realized_pnl += b.realized_profit_usd
            total_skimmed += b.skimmed_profit_usd

            d = b.model_dump()
            for tr_d in d["tranches"]:
                trig = float(tr_d.get("trigger_price") or 0)
                if not no_live_quote and trig > 0 and tr_d["status"] in ("waiting", "staged", "submitted"):
                    tr_d["distance_pct"] = round(((q.price - trig) / trig) * 100.0, 2)
                elif no_live_quote and tr_d["status"] in ("waiting", "staged", "submitted"):
                    tr_d["distance_pct"] = None
                if tr_d["status"] in ("staged", "submitted", "cancel_pending", "unknown"):
                    rem_q = max(int(tr_d["planned_shares"]) - int(tr_d.get("filled_shares") or 0), 0)
                    if rem_q > 0:
                        staged_orders_count += 1
                        f_stg = self._calc_fees("BUY", rem_q, trig, symbol=b.symbol)
                        staged_buy_reserved_usd += f_stg.buy_cash_reserve_net
                elif tr_d["status"] == "waiting" and tr_d["planned_shares"] > 0 and not b.is_paused and b.status != "paused":
                    software_monitored_orders_count += 1

            for tp_d in d["tp_tiers"]:
                targ = float(tp_d.get("target_price") or 0)
                if not no_live_quote and targ > 0 and tp_d["status"] in ("waiting", "staged", "submitted", "armed"):
                    tp_d["distance_pct"] = round(((targ - q.price) / targ) * 100.0, 2)
                elif no_live_quote and tp_d["status"] in ("waiting", "staged", "submitted", "armed"):
                    tp_d["distance_pct"] = None
                if tp_d["status"] in ("staged", "submitted", "cancel_pending", "unknown") and tp_d["planned_shares"] > 0:
                    staged_orders_count += 1
                elif tp_d["status"] in ("waiting", "armed") and tp_d["planned_shares"] > 0 and not b.is_paused and b.status != "paused":
                    software_monitored_orders_count += 1

            disp_bot_q = val_q if (b.total_shares > 0 and val_q is not None) else q
            d["current_price"] = None if no_live_quote else disp_bot_q.price
            d["change_pct"] = None if no_live_quote else disp_bot_q.change_pct
            d["drawdown_from_high_pct"] = None if no_live_quote else disp_bot_q.drawdown_pct
            d["quote_unavailable"] = no_live_quote
            d["is_simulated_override"] = False if no_live_quote else disp_bot_q.is_override
            d["market_value_usd"] = mv
            d["unrealized_pnl_usd"] = unrealized
            d["unrealized_pnl_pct"] = unrealized_pct
            enriched_bots.append(d)

        for mp in manual_positions:
            q = self.broker.get_quote(mp.symbol)
            cost_val = round(mp.shares * mp.avg_cost, 2)
            val_q, val_is_stale = self._resolve_valuation_quote(mp.symbol, q)
            no_live_quote = (not self._is_paper_broker()) and val_q is None
            disp_mp_q = val_q if (mp.shares > 0 and val_q is not None) else q
            if mp.shares > 0 and no_live_quote:
                mv = cost_val
                valuation_uses_cost_fallback = True
            else:
                eff_q = val_q if val_q is not None else q
                mv = round(mp.shares * eff_q.price, 2)
                if mp.shares > 0 and not self._is_paper_broker():
                    if val_is_stale:
                        valuation_stale = True
                    ts_q = str(getattr(eff_q, "timestamp", "") or "").strip()
                    if ts_q and (valuation_as_of is None or ts_q < valuation_as_of):
                        valuation_as_of = ts_q
            unrealized = round(mv - cost_val, 2) if mp.shares > 0 else 0.0
            unrealized_pct = round((unrealized / cost_val) * 100.0, 2) if cost_val > 0 else 0.0
            manual_market_value += mv
            if mp.symbol in ("TSLA", "SPCX"):
                core_stock_market_value += mv
            total_unrealized_pnl += unrealized
            md_item = mp.model_dump()
            md_item["current_price"] = None if no_live_quote else disp_mp_q.price
            md_item["change_pct"] = None if no_live_quote else disp_mp_q.change_pct
            md_item["quote_unavailable"] = no_live_quote
            md_item["market_value_usd"] = mv
            md_item["unrealized_pnl_usd"] = unrealized
            md_item["unrealized_pnl_pct"] = unrealized_pct
            enriched_manual.append(md_item)

        for etf in custom_etfs:
            etf_item = self._enrich_custom_etf(etf)
            custom_etf_market_value += float(etf_item.get("market_value_usd") or 0.0)
            total_unrealized_pnl += float(etf_item.get("unrealized_pnl_usd") or 0.0)
            total_realized_pnl += float(etf_item.get("realized_pnl_usd") or 0.0)
            if etf_item.get("valuation_uses_cost_fallback"):
                valuation_uses_cost_fallback = True
            if etf_item.get("valuation_stale"):
                valuation_stale = True
            ts_e = str(etf_item.get("valuation_as_of") or "").strip()
            if ts_e and (valuation_as_of is None or ts_e < valuation_as_of):
                valuation_as_of = ts_e
            enriched_custom_etfs.append(etf_item)

        non_core_manual_mv = sum(
            m["market_value_usd"] for m in enriched_manual if m["symbol"] not in ("TSLA", "SPCX")
        )
        total_invested_mv = round(
            wide_grid_market_value
            + core_stock_market_value
            + non_core_manual_mv
            + custom_etf_market_value,
            2,
        )
        total_net_worth = round(
            pools.emergency_cash_usd
            + pools.broker_cash_usd
            + pools.sgov_parked_usd
            + pools.skimmed_cash_pool_usd
            + total_invested_mv,
            2,
        )

        # Mask ALL sensitive keys, credentials, and personal IDs when sending settings to frontend!
        safe_settings = settings.model_dump()
        safe_settings["kill_switch"] = bool(settings.kill_switch or self._emergency_kill_latch)
        safe_settings["shioaji_api_key"] = "••••••••" if settings.shioaji_api_key else ""
        safe_settings["shioaji_secret_key"] = "••••••••" if settings.shioaji_secret_key else ""
        safe_settings["shioaji_ca_path"] = "••••••••" if settings.shioaji_ca_path else ""
        safe_settings["shioaji_ca_password"] = "••••••••" if settings.shioaji_ca_password else ""
        safe_settings["shioaji_person_id"] = "••••••••" if settings.shioaji_person_id else ""
        safe_settings["telegram_bot_token"] = "••••••••" if settings.telegram_bot_token else ""
        safe_settings["has_pin"] = bool(settings.access_pin_hash or settings.access_pin)
        safe_settings["access_pin"] = ""
        safe_settings.pop("access_pin_hash", None)

        bot_holdings_mv = round(sum(b["market_value_usd"] for b in enriched_bots), 2)
        total_cash_all = round(
            pools.broker_cash_usd + pools.emergency_cash_usd + pools.skimmed_cash_pool_usd, 2
        )
        market_session = self.get_market_session()
        comp_orders = self.db.list_compensation_orders()
        open_orders = self.db.list_open_orders()
        needs_review = self.db.list_needs_review_orders()
        staged_buy_reserved_usd, unconf_buy_reserved_usd, _ = self._get_buy_reservations(read_only=True)
        local_free_snap = round(max(pools.broker_cash_usd - staged_buy_reserved_usd, 0.0), 2)
        skimmed_snap = round(max(float(pools.skimmed_cash_pool_usd or 0.0), 0.0), 2)
        local_expected_snap = round(pools.broker_cash_usd + skimmed_snap, 2)
        snap_broker_avail: Optional[float] = None
        snap_eff_free = local_free_snap
        strict_live = settings.strict_live_balance_check and self._broker_supports_live_balance_check()
        now_snap_m = time.monotonic()
        with self._bal_cache_lock:
            cached_entry = self._live_balance_cache
            unverified_bal = self._live_balance_unverified_cache
            fail_until_m = self._live_balance_fail_until_mono
            # R3 P3-2: 100% read-only view under lock — NEVER mutate `_blocked_buy_requirements` from dashboard!
            has_fresh_blocks = any(
                v[1] != "insufficient_cash" and (now_snap_m - v[2]) < 120.0
                for v in self._blocked_buy_requirements.values()
            )
            snap_cash_block_active = bool(
                self._cash_block_active
                and (has_fresh_blocks or not self._blocked_buy_requirements)
            )
            snap_cash_block_reason = self._last_cash_block_reason if snap_cash_block_active else ""
            snap_cash_insufficient_orders = [
                {"symbol": k, "required_net_usd": round(v[0], 2), "reason": v[3]}
                for k, v in sorted(self._insufficient_buy_requirements.items())
                if (now_snap_m - v[2]) < 120.0
            ]

        if not self._is_paper_broker() and not self._uses_simulated_cash():
            snap_bal_obj: Optional[BrokerAccountBalance] = None
            if cached_entry is not None:
                snap_bal_obj = cached_entry[1]
            elif now_snap_m < fail_until_m:
                if strict_live:
                    snap_eff_free = 0.0
                elif unverified_bal is not None:
                    snap_bal_obj = unverified_bal
            else:
                recon_cash = self._last_reconciliation.get("cash") or {}
                if recon_cash.get("status") == "unverified":
                    if strict_live:
                        snap_eff_free = 0.0
                    elif unverified_bal is not None:
                        snap_bal_obj = unverified_bal
                elif recon_cash.get("supported") and recon_cash.get("broker_available_cash_usd") is not None:
                    snap_bal_obj = BrokerAccountBalance(
                        available_cash_usd=float(recon_cash["broker_available_cash_usd"]),
                        total_cash_usd=(
                            float(recon_cash["broker_total_cash_usd"])
                            if recon_cash.get("broker_total_cash_usd") is not None
                            else None
                        ),
                        pending_settlement_usd=float(recon_cash.get("pending_settlement_usd") or 0.0),
                        pending_payable_usd=float(recon_cash.get("pending_payable_usd") or 0.0),
                        pending_receivable_usd=float(recon_cash.get("pending_receivable_usd") or 0.0),
                        settlement_verified=True,
                        currency=str(recon_cash.get("currency") or self.currency),
                    )
            if snap_bal_obj is not None:
                if not snap_bal_obj.settlement_verified and strict_live:
                    snap_eff_free = 0.0
                else:
                    try:
                        # R3 P3-1: Share the EXACT same calculation as `_evaluate_buy_cash_gate()`!
                        snap_r_buy, snap_r_sell = self._get_recent_unsettled_fill_cashflows_usd(
                            buy_extra_business_days=0
                        )
                        snap_broker_avail, _, snap_eff_free, *_ = self._compute_live_balance_bounds(
                            snap_bal_obj,
                            local_free=local_free_snap,
                            local_expected_total=local_expected_snap,
                            skimmed_cash=skimmed_snap,
                            all_res=staged_buy_reserved_usd,
                            unconf_res=unconf_buy_reserved_usd,
                            recent_buy_fills=snap_r_buy,
                            recent_sell_fills=snap_r_sell,
                        )
                    except Exception:
                        logger.exception("Failed reading recent order_fills in get_dashboard_snapshot")
                        snap_broker_avail = round(max(float(snap_bal_obj.available_cash_usd), 0.0), 2)
                        snap_eff_free = 0.0 if strict_live else local_free_snap
        queued_comp_count = sum(1 for c in comp_orders if c.status == "queued")
        resting_comp_count = sum(1 for c in comp_orders if c.status == "resting_limit")

        recon_snapshot = dict(self._last_reconciliation)
        recon_snapshot["open_orders_count"] = len(open_orders)
        recon_snapshot["needs_review_count"] = len(needs_review)
        recon_snapshot["corrupt_bots_count"] = len(corrupt_bots)
        recon_snapshot["corrupt_manual_positions_count"] = len(corrupt_manual)
        recon_snapshot["corrupt_custom_etfs_count"] = len(corrupt_etfs)
        if corrupt_manual:
            recon_snapshot["corrupt_manual_positions_warning"] = (
                f"偵測到 {len(corrupt_manual)} 筆手動現股持倉帳本資料異常（"
                + "、".join((c.get("symbol") or "") for c in corrupt_manual)
                + f"），為保護{'持倉資料' if self._is_paper_mode() else '真實持倉'}未自動覆寫，請立即檢查資料庫！"
            )
        if corrupt_etfs:
            recon_snapshot["corrupt_custom_etfs_warning"] = (
                f"偵測到 {len(corrupt_etfs)} 筆自組 ETF 帳本資料異常（"
                + "、".join((c.get("ticker") or c.get("etf_id") or "") for c in corrupt_etfs)
                + f"），為保護{'持倉資料' if self._is_paper_mode() else '真實持倉'}未自動覆寫，請立即檢查資料庫！"
            )
        # Warn loudly if ANY bot built in paper mode is somehow present in non-paper mode!
        paper_bots_present = (not self._is_paper_broker()) and any(
            b.broker_mode in PAPER_ACCOUNT_IDS or b.id in ("bot-smh-01", "bot-grid-02") for b in bots
        )
        if paper_bots_present:
            recon_snapshot["paper_demo_warning"] = (
                (
                    "偵測到紙上模擬（Paper）建立的機器人存在於實盤帳號！請立即清除，避免誤觸實盤委託。"
                    if self.db.active_mode in LIVE_ACCOUNT_IDS
                    else "偵測到紙上模擬（Paper）建立的機器人存在於券商帳號！請先清除，避免誤觸券商委託。"
                )
            )

        return {
            "account": {
                "account_id": self.db.active_mode,
                "label": self.get_account_display_label(settings),
                "broker_type": self.broker.broker_type,
                "market": self.market,
                "currency": self.currency,
                "is_live": self.db.active_mode in LIVE_ACCOUNT_IDS,
                "is_paper": self._is_paper_mode(),
                "is_simulation": self.db.active_mode in SIMULATION_ACCOUNT_IDS,
                "db_file": self.db.get_ledger_filename(),
            },
            "broker": self.get_broker_status(),
            "market_session": market_session.to_dict(),
            "reconciliation": recon_snapshot,
            "anti_default_guard": {
                "strict_live_balance_check": settings.strict_live_balance_check,
                "block_buy_on_cash_mismatch": settings.block_buy_on_cash_mismatch,
                "buy_cash_buffer_pct": float(settings.buy_cash_buffer_pct or 0.0),
                "supports_live_balance_check": self._broker_supports_live_balance_check(),
                "local_free_cash_usd": local_free_snap,
                "broker_available_cash_usd": snap_broker_avail,
                "effective_free_cash_usd": snap_eff_free,
                "cash_block_active": snap_cash_block_active,
                "cash_block_reason": snap_cash_block_reason,
                "cash_insufficient_orders": snap_cash_insufficient_orders,
            },
            "settings": safe_settings,
            "pools": pools.model_dump(),
            "summary": {
                "market": self.market,
                "currency": self.currency,
                "usd_twd_rate": self.market_data.get_usd_twd_rate(),
                "total_net_worth_usd": total_net_worth,
                "total_holdings_value_usd": total_invested_mv,
                "bot_holdings_value_usd": bot_holdings_mv,
                "wide_grid_market_value_usd": round(wide_grid_market_value, 2),
                "core_stock_market_value_usd": round(core_stock_market_value, 2),
                "manual_positions_market_value_usd": round(manual_market_value, 2),
                "custom_etfs_market_value_usd": round(custom_etf_market_value, 2),
                "custom_etfs_count": len(enriched_custom_etfs),
                "available_broker_cash_usd": round(pools.broker_cash_usd, 2),
                "staged_buy_reserved_usd": round(staged_buy_reserved_usd, 2),
                "free_unencumbered_cash_usd": round(
                    max(pools.broker_cash_usd - staged_buy_reserved_usd, 0.0), 2
                ),
                "staged_orders_count": staged_orders_count,
                "open_orders_count": len(open_orders),
                "needs_review_count": len(needs_review),
                "software_monitored_orders_count": software_monitored_orders_count,
                "total_cash_all_usd": total_cash_all,
                "total_unrealized_pnl_usd": round(total_unrealized_pnl, 2),
                "total_realized_pnl_usd": round(total_realized_pnl, 2),
                "manual_realized_pnl_usd": manual_realized_pnl,
                "total_skimmed_profit_usd": round(pools.skimmed_cash_pool_usd, 2),
                "monthly_traded_volume_usd": monthly_vol,
                "monthly_fee_cap_usd": settings.monthly_fee_cap_usd,
                "monthly_quota_pct": round(
                    (monthly_vol / max(settings.monthly_fee_cap_usd, 1.0)) * 100.0, 1
                ),
                "active_bots_count": sum(1 for b in bots if not b.is_paused and b.status != "paused"),
                "pending_signals_count": 0,
                "queued_compensation_count": queued_comp_count,
                "resting_compensation_count": resting_comp_count,
                "valuation_uses_cost_fallback": valuation_uses_cost_fallback,
                "valuation_stale": valuation_stale,
                "valuation_as_of": valuation_as_of,
                "balance_unconfirmed": is_pools_unconfirmed(
                    pools,
                    is_simulation=self.db.active_mode in SIMULATION_ACCOUNT_IDS,
                    positions_count=(
                        sum(1 for b in bots if b.total_shares > 0)
                        + sum(1 for m in manual_positions if m.shares > 0)
                        + sum(1 for e in custom_etfs for c in e.constituents if c.shares > 0)
                    ),
                    has_credentials=bool(
                        self._is_paper_mode()
                        or (settings.shioaji_api_key and settings.shioaji_secret_key)
                    ),
                ),
                "valuation_incomplete": bool(corrupt_bots or corrupt_manual or corrupt_etfs),
            },
            "bots": enriched_bots,
            "custom_etfs": enriched_custom_etfs,
            "manual_positions": enriched_manual,
            "pending_signals": [],
            "compensation_queue": [c.model_dump() for c in comp_orders],
            # Wave 2 (A5): velocity brake removed; empty dict kept for API / frontend type compatibility
            "velocity_guards": {},
            "price_overrides": self.market_data.get_overrides(),
        }
