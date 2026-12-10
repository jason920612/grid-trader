"""Multi-Account Isolation Manager.

Manages 4 physically and logically isolated trading accounts:
  - `paper`: Paper Sandbox (`grid_trader_paper.db`, isolated price-override MarketDataProvider)
  - `shioaji_sim`: SinoPac Shioaji Simulation (`grid_trader_shioaji_sim.db`, override-blocked quotes)
  - `shioaji_live`: SinoPac Shioaji Real-Money Live (`grid_trader_shioaji_live.db`, override-blocked quotes)
  - `ibkr`: Interactive Brokers (`grid_trader_ibkr.db`, override-blocked quotes)

Key isolation & safety guarantees:
1. Independent SQLite DB, StrategyEngine, BrokerAdapter, reconciliation state,
   kill_switch, fee schedule, risk rules, and scoped encrypted broker credentials per account.
2. Paper simulated price overrides are physically isolated inside `paper_market_data` (`allow_overrides=True`)
   and can NEVER affect `live_market_data` (`allow_overrides=False`).
3. Switching the foreground UI account NEVER disconnects or unmonitors active non-paper accounts:
   any non-paper account with active bots, holdings, open/needs_review orders,
   active compensations, or an active broker connection stays continuously monitored in the background.
"""

from __future__ import annotations

import logging
import sqlite3
import threading
import time
from concurrent.futures import ThreadPoolExecutor, wait as cf_wait
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Optional

from ..brokers.base import is_quote_valuation_stale
from ..brokers.free_market_data import KBarHistoryStore
from ..brokers.paper import MarketDataProvider
from ..database import (
    ACCOUNT_IDS,
    DEFAULT_ACCOUNT_LABELS,
    Database,
    LIVE_ACCOUNT_IDS,
    PAPER_ACCOUNT_IDS,
    SHIOAJI_ACCOUNT_IDS,
    SIMULATION_ACCOUNT_IDS,
    TW_ACCOUNT_IDS,
    account_currency,
    account_market,
    is_pools_unconfirmed,
)
from ..models import BrokerType
from ..secrets_store import SecretsStore
from .strategy_engine import StrategyEngine, check_mutation_cancelled

logger = logging.getLogger(__name__)


@dataclass
class AccountContext:
    account_id: BrokerType
    db: Database
    market_data: MarketDataProvider
    engine: StrategyEngine


class AccountManager:
    def __init__(
        self,
        db_path: str | Path,
        on_event: Optional[Callable[[dict[str, Any]], None]] = None,
        on_notify_events: Optional[Callable[[list[dict[str, Any]]], None]] = None,
        enable_live_yahoo: bool = True,
        cache_ttl_sec: int = 60,
    ) -> None:
        raw_path = str(db_path)
        self._is_memory = raw_path == ":memory:"
        self._db_path = Path(raw_path)
        self._switch_lock = threading.RLock()
        self._recovery_lock = threading.RLock()
        self._recovered_accounts: set[BrokerType] = set()
        self._on_notify_events = on_notify_events

        self.secrets_store = SecretsStore(
            data_dir=Path(".") if self._is_memory else self._db_path.parent,
            in_memory=self._is_memory,
        )
        self._shared_mem_conns: Optional[dict[str, sqlite3.Connection]] = (
            {} if self._is_memory else None
        )

        # Physically isolated MarketDataProviders by BOTH market (US vs TW) and sandbox (Paper vs Live/Sim):
        # Paper allows simulated price overrides; Live/Sim/IBKR strictly forbid them!
        self.paper_market_data = MarketDataProvider(
            cache_ttl_sec=cache_ttl_sec,
            enable_live_yahoo=enable_live_yahoo,
            allow_overrides=True,
            market="US",
        )
        self.live_market_data = MarketDataProvider(
            cache_ttl_sec=cache_ttl_sec,
            enable_live_yahoo=enable_live_yahoo,
            allow_overrides=False,
            market="US",
        )
        self.paper_market_data_tw = MarketDataProvider(
            cache_ttl_sec=cache_ttl_sec,
            enable_live_yahoo=enable_live_yahoo,
            allow_overrides=True,
            market="TW",
        )
        self.live_market_data_tw = MarketDataProvider(
            cache_ttl_sec=cache_ttl_sec,
            enable_live_yahoo=enable_live_yahoo,
            allow_overrides=False,
            market="TW",
        )

        self._accounts: dict[BrokerType, AccountContext] = {}
        for acct_id in ACCOUNT_IDS:
            acct_db = Database(
                db_path,
                fixed_mode=acct_id,
                shared_secrets_store=self.secrets_store,
                shared_mem_conns=self._shared_mem_conns,
            )
            if acct_id == "paper":
                md = self.paper_market_data
            elif acct_id == "paper_tw":
                md = self.paper_market_data_tw
            elif acct_id in TW_ACCOUNT_IDS:
                md = self.live_market_data_tw
            else:
                md = self.live_market_data
            eng = StrategyEngine(
                db=acct_db,
                market_data=md,
                on_event=on_event,
                on_notify_events=on_notify_events,
                auto_connect=(acct_id in PAPER_ACCOUNT_IDS),
            )
            self._accounts[acct_id] = AccountContext(
                account_id=acct_id,
                db=acct_db,
                market_data=md,
                engine=eng,
            )

        self.config_db: Database = self._accounts["paper"].db
        # R3-P2-1: Attach shared global config DB persistent stock split store to ALL providers!
        self.paper_market_data.set_split_store(self.config_db)
        self.live_market_data.set_split_store(self.config_db)
        self.paper_market_data_tw.set_split_store(self.config_db)
        self.live_market_data_tw.set_split_store(self.config_db)
        # Persistent long-range FREE daily K-bar cache: a SEPARATE SQLite file next to the account DBs (never a
        # trading ledger). In-memory DB mode keeps the cache in RAM. Shared by all four providers (US/TW).
        try:
            hist_path = ":memory:" if self._is_memory else str(self._db_path.parent / "market_kbar_cache.sqlite3")
            self.kbar_history_store: Optional[KBarHistoryStore] = KBarHistoryStore(hist_path)
        except Exception as exc:
            logger.warning("Persistent K-bar history cache unavailable (%s); using RAM-only cache", exc)
            self.kbar_history_store = None
        for md_p in (
            self.paper_market_data,
            self.live_market_data,
            self.paper_market_data_tw,
            self.live_market_data_tw,
        ):
            md_p.set_history_store(self.kbar_history_store)
        self._active_account_id: BrokerType = self.config_db.get_active_account_id()
        # P2-8: Immutable set of managed StrategyEngine instances for race-free test-monkeypatch detection
        self._engine_set: frozenset[StrategyEngine] = frozenset(
            ctx.engine for ctx in self._accounts.values()
        )
        # P2-4 (Round 5): One long-lived 1-worker summary executor + in-flight Future coalescing per account
        # so polling `GET /api/accounts` & `GET /api/dashboard` concurrently shares healthy in-flight reads
        # without false timeouts while locked SQLite DBs NEVER leak threads!
        self._summary_lock = threading.Lock()
        self._summary_executors: dict[BrokerType, ThreadPoolExecutor] = {}
        # R2 P3-9 / R3 P3-1: Strict 2-slot (`running` + `queued`) per-account summary scheduler:
        # - `_summary_running[aid] = (ver_at_start, started_mono, fut)` is set ONLY when `_load_one` begins running.
        # - `_summary_queued[aid] = fut` holds at most ONE not-yet-started future; any post-mutation caller arriving
        #   before it begins reuses it safely because it is guaranteed to read SQLite AFTER those commits!
        self._summary_versions: dict[BrokerType, int] = {aid: 0 for aid in ACCOUNT_IDS}
        self._summary_running: dict[BrokerType, tuple[int, float, Any]] = {}
        self._summary_queued: dict[BrokerType, Any] = {}

    def bump_summary_version(self, acct_id: Optional[str] = None) -> None:
        """Increment per-account summary version so subsequent reads never coalesce onto pre-mutation futures."""
        with self._summary_lock:
            targets = ACCOUNT_IDS if acct_id is None else (acct_id,)
            for aid in targets:
                if aid in self._summary_versions:
                    self._summary_versions[aid] = self._summary_versions.get(aid, 0) + 1

    @property
    def active_account_id(self) -> BrokerType:
        return self._active_account_id

    def get_active_account_id(self) -> BrokerType:
        return self._active_account_id

    def get_active_account(self) -> AccountContext:
        return self._accounts[self._active_account_id]

    def get_account(self, account_id: Optional[str] = None) -> AccountContext:
        if account_id is None or not str(account_id).strip():
            return self._accounts[self._active_account_id]
        key = str(account_id).strip()
        if key not in ACCOUNT_IDS:
            raise ValueError(
                f"未知的帳號代碼：{key}（有效帳號：{', '.join(ACCOUNT_IDS)}）"
            )
        return self._accounts[key]  # type: ignore[index]

    def iter_accounts(self) -> list[AccountContext]:
        return [self._accounts[acct_id] for acct_id in ACCOUNT_IDS]

    @staticmethod
    def _has_broker_credentials(acct: AccountContext) -> bool:
        if acct.account_id in PAPER_ACCOUNT_IDS:
            return True
        if acct.account_id in SHIOAJI_ACCOUNT_IDS:
            s = acct.db.get_settings()
            return bool(
                (s.shioaji_api_key or "").strip()
                and (s.shioaji_secret_key or "").strip()
            )
        return False

    ALLOWED_CRED_COPY_PAIRS: frozenset[tuple[BrokerType, BrokerType]] = frozenset(
        {
            ("shioaji_sim", "shioaji_tw_sim"),
            ("shioaji_tw_sim", "shioaji_sim"),
            ("shioaji_live", "shioaji_tw_live"),
            ("shioaji_tw_live", "shioaji_live"),
        }
    )

    def copy_shioaji_credentials(
        self,
        source_account_id: str,
        target_account_id: str,
        *,
        allow_cross_tier: bool = False,
    ) -> dict[str, Any]:
        """Safely copy Shioaji API Key / Secret Key / CA config between Shioaji accounts.
        - Default (`allow_cross_tier=False`) strictly permits same-tier US <-> TW pairs
          (`shioaji_sim <-> shioaji_tw_sim` or `shioaji_live <-> shioaji_tw_live`).
        - Explicit `allow_cross_tier=True` allows copying SinoPac's shared API Key/CA between
          configured Shioaji accounts (e.g. `shioaji_sim -> shioaji_tw_live`) ONLY upon explicit
          user confirmation; target account's `shioaji_simulation` mode stays strictly pinned!
        Never exposes secret values in response!
        """
        src = (source_account_id or "").strip()
        tgt = (target_account_id or "").strip()
        if allow_cross_tier:
            if src not in SHIOAJI_ACCOUNT_IDS or tgt not in SHIOAJI_ACCOUNT_IDS or src == tgt:
                raise ValueError(f"無效的永豐帳號憑證複製組合：{src} -> {tgt}")
        elif (src, tgt) not in self.ALLOWED_CRED_COPY_PAIRS:
            raise ValueError(
                f"僅允許於同環境永豐帳號間帶入憑證（模擬↔模擬 或 實盤↔實盤），禁止跨環境複製：{src} -> {tgt}"
            )
        legacy_owner = self.config_db._legacy_secrets_owner_mode()
        copied_fields = self.secrets_store.copy_broker_secrets(
            src, tgt, legacy_fallback_mode=legacy_owner
        )
        if not copied_fields:
            raise ValueError(
                f"來源帳號「{DEFAULT_ACCOUNT_LABELS.get(src, src)}」尚未儲存永豐 API 金鑰或憑證"  # type: ignore[arg-type]
            )
        target_ctx = self._accounts[tgt]  # type: ignore[index]
        # P1-8: Always go through `reload_broker(auto_connect=False)` so generation bump,
        # `set_order_callback`, `set_sync_trigger`, and balance cache invalidation are all properly wired!
        # Never swallow rebuild failures and falsely return `ok: True`.
        broker_status = target_ctx.engine.reload_broker(_check_cancel=False, auto_connect=False)
        self.bump_summary_version(tgt)
        return {
            "ok": True,
            "source_account_id": src,
            "target_account_id": tgt,
            "copied_fields": copied_fields,
            "broker": broker_status,
            "message": f"已從「{DEFAULT_ACCOUNT_LABELS.get(src, src)}」帶入 {len(copied_fields)} 項永豐 API／CA 設定至「{DEFAULT_ACCOUNT_LABELS.get(tgt, tgt)}」",  # type: ignore[arg-type]
        }

    def ensure_account_startup_recovered(self, acct_id: BrokerType) -> list[dict[str, Any]]:
        """P1-1: Per-account startup recovery designed to run inside each account's own supervised monitor
        (with automatic retry on failure so a hung/broken sim can NEVER delay or abort Live recovery!).
        """
        with self._recovery_lock:
            if acct_id in self._recovered_accounts:
                return []

        acct = self._accounts[acct_id]
        if acct_id in PAPER_ACCOUNT_IDS:
            evs = acct.engine.recover_on_startup()
            acct.engine._tag_events(evs)
            if acct_id == "paper":
                try:
                    acct.engine.seed_initial_demo_data_if_empty()
                except Exception:
                    logger.exception("Paper demo seeding check failed")
            with self._recovery_lock:
                self._recovered_accounts.add(acct_id)
            return evs

        # Non-paper: check if engaged using fail-CLOSED predicate (never raises out!)
        if not self.is_account_monitored(acct_id):
            return []

        try:
            if self._has_broker_credentials(acct) and not acct.engine.broker.is_healthy():
                acct.engine.ensure_broker_connected_safe()
        except Exception:
            logger.exception("Startup ensure_broker_connected_safe failed for %s", acct_id)

        evs = acct.engine.recover_on_startup()
        acct.engine._tag_events(evs)
        with self._recovery_lock:
            self._recovered_accounts.add(acct_id)
        return evs

    def initialize_on_startup(self) -> list[dict[str, Any]]:
        """Legacy synchronous helper: recovers Paper + Live FIRST (US & TW) + Sim + IBKR with per-account fault isolation."""
        all_events: list[dict[str, Any]] = []
        for acct_id in (
            "paper",
            "paper_tw",
            "shioaji_live",
            "shioaji_tw_live",
            "shioaji_sim",
            "shioaji_tw_sim",
            "ibkr",
        ):
            try:
                evs = self.ensure_account_startup_recovered(acct_id)  # type: ignore[arg-type]
                all_events.extend(evs)
            except Exception:
                logger.exception("Startup recovery failed for account %s", acct_id)
        return all_events

    def switch_account(
        self,
        target_id: str,
        confirm_live_switch: bool = False,
        caller_account_id: Optional[str] = None,
    ) -> dict[str, Any]:
        """Switch the persisted default foreground account WITHOUT tearing down active background accounts.
        - P1-7: Enforce `confirm_live_switch=True` whenever entering `shioaji_live` from another account
          (checked against BOTH `caller_account_id` AND global `_active_account_id`!).
        - P2-2: Mark recovered ONLY after `recover_on_startup()` succeeds, AND emit/notify any discovered fills!
        """
        key = (target_id or "").strip()
        if key not in ACCOUNT_IDS:
            raise ValueError(
                f"未知的帳號代碼：{key}（有效帳號：{', '.join(ACCOUNT_IDS)}）"
            )
        acct_id: BrokerType = key  # type: ignore[assignment]
        caller = (caller_account_id or "").strip()

        with self._switch_lock:
            check_mutation_cancelled("switch_account")
            needs_live_confirm = acct_id in LIVE_ACCOUNT_IDS and (
                (caller and caller != acct_id)
                or (not caller and self._active_account_id != acct_id)
            )
            if needs_live_confirm and not confirm_live_switch:
                live_label = DEFAULT_ACCOUNT_LABELS.get(acct_id, acct_id)
                raise ValueError(
                    f"切換至「{live_label} ({acct_id})」需要明確二次確認（confirm_live_switch=true）"
                )
            prev_id = self._active_account_id
            self._active_account_id = acct_id
            self.config_db.set_active_account_id(acct_id)
        self.bump_summary_version(None)

        target = self._accounts[acct_id]
        recovery_events: list[dict[str, Any]] = []
        # Lazily connect & recover target non-paper account outside _switch_lock so other accounts never stall
        if acct_id not in PAPER_ACCOUNT_IDS:
            try:
                if self._has_broker_credentials(target) and not target.engine.broker.is_healthy():
                    target.engine.ensure_broker_connected_safe()
                if acct_id not in self._recovered_accounts:
                    recovery_events = target.engine.recover_on_startup()
                    target.engine._tag_events(recovery_events)
                    # P2-2: Mark recovered ONLY AFTER recover_on_startup() completes without raising!
                    self._recovered_accounts.add(acct_id)
                    if recovery_events and self._on_notify_events:
                        try:
                            self._on_notify_events(recovery_events)
                        except Exception:
                            logger.exception("Failed notifying lazy-switch recovery events for %s", acct_id)
            except Exception:
                logger.exception("Lazy connect/recovery failed when switching to %s", acct_id)

        return {
            "ok": True,
            "previous_account_id": prev_id,
            "active_account_id": acct_id,
            "account": self.get_account_summary(acct_id),
            "recovery_events": recovery_events,
        }

    def is_account_monitored(self, acct_id: BrokerType) -> bool:
        """P2-4: Fail-CLOSED per-account monitoring predicate.
        - Active foreground account is always monitored (Paper ONLY when foreground).
        - Any non-paper account with active trading state OR connected broker OR check failure is monitored!
        """
        acct = self._accounts[acct_id]
        # P2-2: Keep account actively monitored while an in-memory kill latch is awaiting DB persistence!
        if acct.engine._emergency_kill_latch:
            try:
                if not acct.db.get_kill_switch_flag():
                    return True
            except Exception:
                return True
        if acct_id == self._active_account_id:
            return True
        if acct_id in PAPER_ACCOUNT_IDS:
            return False
        try:
            if acct.db.has_active_trading_state():
                return True
        except Exception:
            logger.exception(
                "has_active_trading_state failed for %s — failing CLOSED (keeping monitored)",
                acct_id,
            )
            return True
        try:
            if acct.engine.broker.get_status().connected:
                return True
        except Exception:
            logger.exception(
                "broker.get_status failed for %s — failing CLOSED (keeping monitored)",
                acct_id,
            )
            return True
        return False

    def list_monitored_account_ids(self) -> list[BrokerType]:
        """Return all accounts that must be evaluated/reconciled in background (fail-CLOSED on errors)."""
        return [acct_id for acct_id in ACCOUNT_IDS if self.is_account_monitored(acct_id)]

    def _estimate_account_valuation(
        self,
        acct: AccountContext,
        bots: list[Any],
        manual_positions: list[Any],
        custom_etfs: list[Any],
        pools: Any,
    ) -> tuple[float, float, bool, bool, Optional[str]]:
        """Zero-network, override-isolated per-account holdings & net worth valuation.
        For non-paper accounts, compares freshness between Shioaji `_snap_cache` and Yahoo cache,
        strictly rejects static `$100` placeholders and overrides, falls back honestly to cost basis
        when no real quote is cached yet, and surfaces `(valuation_stale, valuation_as_of)`.
        """
        is_paper = acct.account_id in PAPER_ACCOUNT_IDS
        quote_cache_local: dict[str, tuple[Optional[Any], Optional[float]]] = {}
        used_cost_fallback = False
        valuation_stale = False
        oldest_as_of: Optional[str] = None

        def _resolve_val_price(
            symbol: str, avg_cost: float, total_cost_basis: float = 0.0, shares: int = 0
        ) -> float:
            nonlocal used_cost_fallback, valuation_stale, oldest_as_of
            if shares <= 0:
                return 0.0
            sym = symbol.upper().strip()
            if sym not in quote_cache_local:
                q, age_s = acct.engine.broker.get_cached_quote_with_age(sym)
                if q is None and not is_paper:
                    q, age_s = acct.market_data.get_cached_raw_quote_with_age_no_override(sym)
                elif q is None and is_paper:
                    q, age_s = acct.market_data.get_cached_or_fallback_quote(sym), 0.0
                quote_cache_local[sym] = (q, age_s)
            q_hit, age_hit = quote_cache_local[sym]
            if q_hit is not None and acct.engine._is_quote_usable_for_valuation(q_hit):
                if not is_paper:
                    if is_quote_valuation_stale(q_hit, age_hit):
                        valuation_stale = True
                    ts_str = str(getattr(q_hit, "timestamp", "") or "").strip()
                    if ts_str and (oldest_as_of is None or ts_str < oldest_as_of):
                        oldest_as_of = ts_str
                return round(shares * float(q_hit.price), 2)
            used_cost_fallback = True
            if total_cost_basis > 0:
                return round(float(total_cost_basis), 2)
            if avg_cost > 0:
                return round(shares * float(avg_cost), 2)
            return 0.0

        holdings_mv = 0.0
        for b in bots:
            if b.custom_etf_id:
                for c in b.etf_constituents:
                    holdings_mv += _resolve_val_price(
                        c.symbol, c.avg_cost, total_cost_basis=c.total_cost_basis, shares=c.shares
                    )
            elif b.total_shares > 0:
                holdings_mv += _resolve_val_price(b.symbol, b.avg_cost, shares=b.total_shares)
        for mp in manual_positions:
            if mp.shares > 0:
                holdings_mv += _resolve_val_price(mp.symbol, mp.avg_cost, shares=mp.shares)
        for etf in custom_etfs:
            for c in etf.constituents:
                if c.shares > 0:
                    holdings_mv += _resolve_val_price(
                        c.symbol,
                        c.avg_cost,
                        total_cost_basis=c.total_cost_basis,
                        shares=c.shares,
                    )

        holdings_mv = round(holdings_mv, 2)
        total_cash = (
            float(pools.emergency_cash_usd or 0.0)
            + float(pools.broker_cash_usd or 0.0)
            + float(pools.sgov_parked_usd or 0.0)
            + float(pools.skimmed_cash_pool_usd or 0.0)
        )
        net_worth = round(total_cash + holdings_mv, 2)
        return holdings_mv, net_worth, used_cost_fallback, valuation_stale, oldest_as_of

    def get_account_summary(
        self,
        acct_id: BrokerType,
        monitored_ids: Optional[set[BrokerType]] = None,
    ) -> dict[str, Any]:
        acct = self._accounts[acct_id]
        settings = acct.db.get_settings()
        # P3-10 / P3-11: Read pools + bots + manual_positions + custom_etfs inside ONE SQLite snapshot tx!
        pools, bots, _, manual_positions, _, custom_etfs, corrupt_etfs = (
            acct.db.get_portfolio_valuation_snapshot(fail_on_corrupt_bot_or_manual=True)
        )
        open_orders = acct.db.list_open_orders()
        needs_review = acct.db.list_needs_review_orders()
        comps = acct.db.list_compensation_orders()
        queued_comps = sum(1 for c in comps if c.status in ("queued", "resting_limit"))
        status = acct.engine.broker.get_status()

        # P2-2: Check ONLY this account's own monitored state (NEVER scan other accounts' DBs!)
        if monitored_ids is not None:
            is_mon = acct_id in monitored_ids
        else:
            is_mon = self.is_account_monitored(acct_id)

        active_bots_count = sum(
            1 for b in bots if not b.is_paused and b.status != "paused"
        )
        etf_held_positions = sum(
            1 for etf in custom_etfs for c in etf.constituents if c.shares > 0
        )
        positions_count = (
            sum(1 for b in bots if b.total_shares > 0)
            + sum(1 for m in manual_positions if m.shares > 0)
            + etf_held_positions
        )
        holdings_mv_native, net_worth_native, used_cost_fallback, valuation_stale, valuation_as_of = (
            self._estimate_account_valuation(acct, bots, manual_positions, custom_etfs, pools)
        )
        mkt = account_market(acct_id)
        ccy = account_currency(acct_id)
        fx_rate = self.get_cached_usd_twd_rate()
        to_usd_div = fx_rate if (ccy == "TWD" and fx_rate > 0) else 1.0

        has_creds = self._has_broker_credentials(acct)
        balance_unconfirmed = is_pools_unconfirmed(
            pools,
            is_simulation=(acct_id in SIMULATION_ACCOUNT_IDS),
            positions_count=positions_count,
            has_credentials=has_creds,
        )
        label = (settings.account_label or "").strip() or DEFAULT_ACCOUNT_LABELS.get(
            acct_id, acct_id
        )

        latched = bool(acct.engine._emergency_kill_latch)
        persisted_kill = bool(settings.kill_switch)
        kill_on = bool(persisted_kill or latched)
        kill_mem_only = bool(latched and not persisted_kill)

        return {
            "account_id": acct_id,
            "label": label,
            "default_label": DEFAULT_ACCOUNT_LABELS.get(acct_id, acct_id),
            "broker_type": acct_id,
            "market": mkt,
            "currency": ccy,
            "is_active": acct_id == self._active_account_id,
            "is_live": acct_id in LIVE_ACCOUNT_IDS,
            "is_paper": acct_id in PAPER_ACCOUNT_IDS,
            "is_simulation": acct_id in SIMULATION_ACCOUNT_IDS,
            "is_monitored_in_background": (is_mon and acct_id != self._active_account_id),
            "kill_switch": kill_on,
            "kill_switch_in_memory_only": kill_mem_only,
            "kill_switch_state": "on_memory_only" if kill_mem_only else ("on" if kill_on else "off"),
            "kill_switch_unknown": False,
            "has_credentials": has_creds,
            "connected": bool(status.connected),
            "broker_healthy": bool(acct.engine.broker.is_healthy()),
            "broker_account_id": status.account_id or "",
            "broker_message": status.message or "",
            "subscribed_count": int(getattr(status, "subscribed_count", 0) or 0),
            "subscription_limit": int(getattr(status, "subscription_limit", 150) or 150),
            "usage_bytes": getattr(status, "usage_bytes", None),
            "usage_limit_bytes": getattr(status, "usage_limit_bytes", None),
            "usage_remaining_bytes": getattr(status, "usage_remaining_bytes", None),
            # Native currency values (USD for US accounts, TWD for TW accounts)
            "broker_cash_native": round(pools.broker_cash_usd, 2),
            "emergency_cash_native": round(pools.emergency_cash_usd, 2),
            "skimmed_cash_pool_native": round(pools.skimmed_cash_pool_usd, 2),
            "sgov_parked_native": round(pools.sgov_parked_usd, 2),
            "holdings_value_native": holdings_mv_native,
            "net_worth_native": net_worth_native,
            # USD-normalized values for cross-account aggregation
            "broker_cash_usd": round(pools.broker_cash_usd / to_usd_div, 2),
            "emergency_cash_usd": round(pools.emergency_cash_usd / to_usd_div, 2),
            "skimmed_cash_pool_usd": round(pools.skimmed_cash_pool_usd / to_usd_div, 2),
            "sgov_parked_usd": round(pools.sgov_parked_usd / to_usd_div, 2),
            "holdings_value_usd": round(holdings_mv_native / to_usd_div, 2),
            "net_worth_usd": round(net_worth_native / to_usd_div, 2),
            "valuation_uses_cost_fallback": used_cost_fallback,
            "valuation_stale": valuation_stale,
            "valuation_as_of": valuation_as_of,
            "balance_unconfirmed": balance_unconfirmed,
            "corrupt_etfs_count": len(corrupt_etfs),
            "valuation_incomplete": bool(corrupt_etfs),
            "bots_count": len(bots),
            "active_bots_count": active_bots_count,
            "custom_etfs_count": len(custom_etfs),
            "positions_count": positions_count,
            "open_orders_count": len(open_orders),
            "needs_review_count": len(needs_review),
            "pending_signals_count": 0,
            "queued_compensation_count": queued_comps,
            "reconciliation_status": str(
                acct.engine._last_reconciliation.get("status") or ""
            ),
            "db_file": acct.db.get_ledger_filename(),
        }

    def _build_fallback_summary(
        self,
        acct_id: BrokerType,
        err_msg: str,
        try_read_kill_flag: bool = True,
    ) -> dict[str, Any]:
        """P2-2 / P2-4: Build degraded fallback summary for one account without blocking other accounts."""
        acct = self._accounts[acct_id]
        latched = bool(acct.engine._emergency_kill_latch)
        persisted_kill: Optional[bool] = None
        if try_read_kill_flag:
            try:
                persisted_kill = bool(acct.db.get_kill_switch_flag())
            except Exception:
                persisted_kill = None

        if persisted_kill is None:
            fb_kill_on = latched
            fb_mem_only = latched
            fb_kill_state = "on_memory_only" if latched else "unknown"
            fb_kill_unknown = not latched
        else:
            fb_kill_on = bool(persisted_kill or latched)
            fb_mem_only = bool(latched and not persisted_kill)
            fb_kill_state = (
                "on_memory_only" if fb_mem_only else ("on" if fb_kill_on else "off")
            )
            fb_kill_unknown = False

        # Fail CLOSED on background monitoring indicator for non-paper accounts
        is_bg_mon = acct_id != self._active_account_id and acct_id not in PAPER_ACCOUNT_IDS
        mkt = account_market(acct_id)
        ccy = account_currency(acct_id)
        return {
            "account_id": acct_id,
            "label": DEFAULT_ACCOUNT_LABELS.get(acct_id, acct_id),
            "default_label": DEFAULT_ACCOUNT_LABELS.get(acct_id, acct_id),
            "broker_type": acct_id,
            "market": mkt,
            "currency": ccy,
            "is_active": acct_id == self._active_account_id,
            "is_live": acct_id in LIVE_ACCOUNT_IDS,
            "is_paper": acct_id in PAPER_ACCOUNT_IDS,
            "is_simulation": acct_id in SIMULATION_ACCOUNT_IDS,
            "is_monitored_in_background": is_bg_mon,
            "kill_switch": fb_kill_on,
            "kill_switch_in_memory_only": fb_mem_only,
            "kill_switch_state": fb_kill_state,
            "kill_switch_unknown": fb_kill_unknown,
            "has_credentials": False,
            "connected": False,
            "broker_healthy": False,
            "broker_account_id": "",
            "broker_message": f"帳本讀取異常：{err_msg}",
            "subscribed_count": 0,
            "subscription_limit": 150,
            "usage_bytes": None,
            "usage_limit_bytes": None,
            "usage_remaining_bytes": None,
            "broker_cash_native": 0.0,
            "emergency_cash_native": 0.0,
            "skimmed_cash_pool_native": 0.0,
            "sgov_parked_native": 0.0,
            "holdings_value_native": None,
            "net_worth_native": None,
            "broker_cash_usd": 0.0,
            "emergency_cash_usd": 0.0,
            "skimmed_cash_pool_usd": 0.0,
            "sgov_parked_usd": 0.0,
            "holdings_value_usd": None,
            "net_worth_usd": None,
            "valuation_uses_cost_fallback": False,
            "valuation_stale": False,
            "valuation_as_of": None,
            "balance_unconfirmed": False,
            "corrupt_etfs_count": 0,
            "valuation_incomplete": True,
            "bots_count": 0,
            "active_bots_count": 0,
            "custom_etfs_count": 0,
            "positions_count": 0,
            "open_orders_count": 0,
            "needs_review_count": 0,
            "pending_signals_count": 0,
            "queued_compensation_count": 0,
            "reconciliation_status": "error",
            "db_file": acct.db.get_ledger_filename(),
            "summary_error": err_msg,
        }

    def _get_summary_executor(self, aid: BrokerType) -> ThreadPoolExecutor:
        with self._summary_lock:
            ex = self._summary_executors.get(aid)
            if ex is None or getattr(ex, "_shutdown", False):
                ex = ThreadPoolExecutor(max_workers=1, thread_name_prefix=f"sum-{aid}")
                self._summary_executors[aid] = ex
            return ex

    def _load_account_summaries_bounded(
        self,
        account_ids: tuple[BrokerType, ...] | list[BrokerType],
        per_account_timeout_sec: float = 2.0,
        precomputed: Optional[dict[BrokerType, dict[str, Any]]] = None,
    ) -> list[dict[str, Any]]:
        results_map: dict[BrokerType, dict[str, Any]] = {}
        # fut -> (aid, deadline_mono, effective_budget_sec)
        fut_deadlines: dict[Any, tuple[BrokerType, float, float]] = {}
        timeout_s = max(float(per_account_timeout_sec), 0.1)

        for aid in account_ids:
            if precomputed and aid in precomputed:
                results_map[aid] = dict(precomputed[aid])
                continue
            now_m = time.monotonic()
            reused_fut = None
            fast_timeout = False
            eff_budget = timeout_s
            with self._summary_lock:
                cur_ver = self._summary_versions.get(aid, 0)
                running = self._summary_running.get(aid)
                queued_fut = self._summary_queued.get(aid)
                running_active = running is not None and not running[2].done()
                running_rem = 0.0
                if running_active:
                    run_ver, run_started, run_fut = running
                    elapsed_run = max(now_m - run_started, 0.0)
                    if elapsed_run >= timeout_s:
                        fast_timeout = True
                    elif run_ver == cur_ver:
                        reused_fut = run_fut
                        eff_budget = max(timeout_s - elapsed_run, 0.05)
                    else:
                        running_rem = max(timeout_s - elapsed_run, 0.0)
                if reused_fut is None and not fast_timeout:
                    if queued_fut is not None and not queued_fut.done():
                        # Queued task hasn't entered `_load_one` yet -> guaranteed to read DB >= cur_ver!
                        # Give it the currently running read's remaining budget + its own full `timeout_s`.
                        reused_fut = queued_fut
                        eff_budget = min(running_rem + timeout_s, 2.0 * timeout_s)
                    else:
                        ex = self._summary_executors.get(aid)
                        if ex is None or getattr(ex, "_shutdown", False):
                            ex = ThreadPoolExecutor(max_workers=1, thread_name_prefix=f"sum-{aid}")
                            self._summary_executors[aid] = ex

                        fut_holder: list[Any] = [None]

                        def _load_one(_aid: BrokerType = aid, _fh: list[Any] = fut_holder) -> dict[str, Any]:
                            with self._summary_lock:
                                my_fut = _fh[0]
                                if self._summary_queued.get(_aid) is my_fut:
                                    self._summary_queued.pop(_aid, None)
                                # Capture version right when execution starts (before DB snapshot read!)
                                start_ver = self._summary_versions.get(_aid, 0)
                                self._summary_running[_aid] = (start_ver, time.monotonic(), my_fut)
                            try:
                                return self.get_account_summary(_aid)
                            except Exception as exc:
                                logger.exception("Failed building account summary for %s", _aid)
                                return self._build_fallback_summary(_aid, str(exc), try_read_kill_flag=True)
                            finally:
                                with self._summary_lock:
                                    cur_r = self._summary_running.get(_aid)
                                    if cur_r is not None and cur_r[2] is _fh[0]:
                                        self._summary_running.pop(_aid, None)

                        try:
                            new_fut = ex.submit(_load_one)
                            fut_holder[0] = new_fut
                            self._summary_queued[aid] = new_fut
                            # R4 P3-1: If queued behind a healthy running read, allow remaining running time + full timeout_s
                            eff_budget = (
                                min(running_rem + timeout_s, 2.0 * timeout_s)
                                if running_active
                                else timeout_s
                            )
                            fut_deadlines[new_fut] = (aid, now_m + eff_budget, eff_budget)
                        except Exception as exc:
                            results_map[aid] = self._build_fallback_summary(
                                aid, str(exc), try_read_kill_flag=False
                            )

            if fast_timeout:
                results_map[aid] = self._build_fallback_summary(
                    aid,
                    "帳本讀取逾時（前次查詢仍在等待資料庫鎖定釋放）",
                    try_read_kill_flag=False,
                )
            elif reused_fut is not None:
                fut_deadlines[reused_fut] = (aid, now_m + eff_budget, eff_budget)

        # Wait iteratively so each future gets its own exact deadline (e.g., 2s direct vs up to 4s queued behind running)
        pending = set(fut_deadlines.keys())
        while pending:
            now_w = time.monotonic()
            expired = [f for f in pending if fut_deadlines[f][1] <= now_w]
            for fut in expired:
                pending.discard(fut)
                aid, _, eff_b = fut_deadlines[fut]
                if fut.done():
                    try:
                        results_map[aid] = dict(fut.result())
                    except Exception as exc:
                        results_map[aid] = self._build_fallback_summary(aid, str(exc), try_read_kill_flag=True)
                else:
                    logger.warning("Account summary timed out for %s after %.1fs", aid, eff_b)
                    results_map[aid] = self._build_fallback_summary(
                        aid,
                        f"帳本讀取逾時（超過 {eff_b:.1f}s，資料庫可能被鎖定）",
                        try_read_kill_flag=False,
                    )
            if not pending:
                break
            next_deadline = min(fut_deadlines[f][1] for f in pending)
            wait_slice = max(next_deadline - time.monotonic(), 0.01)
            done, _ = cf_wait(pending, timeout=wait_slice, return_when="FIRST_COMPLETED")
            for fut in done:
                pending.discard(fut)
                aid, _, _ = fut_deadlines[fut]
                try:
                    # Shallow copy so concurrent callers mutating fields (e.g. monitor_status) never race!
                    results_map[aid] = dict(fut.result())
                except Exception as exc:
                    results_map[aid] = self._build_fallback_summary(aid, str(exc), try_read_kill_flag=True)

        return [results_map[aid] for aid in account_ids]

    def list_accounts_summary(self, per_account_timeout_sec: float = 2.0) -> list[dict[str, Any]]:
        """P2-2 (Round 4) & P2-4 (Round 5): Load all 4 account summaries IN PARALLEL using ONE long-lived
        single-worker executor per account with an in-flight guard so a locked SQLite DB:
        1) NEVER stalls `GET /api/accounts` or hides Live's status, AND
        2) NEVER spawns unbounded worker threads across repeated polls (skips stuck account immediately)!
        """
        return self._load_account_summaries_bounded(ACCOUNT_IDS, per_account_timeout_sec=per_account_timeout_sec)

    @staticmethod
    def _live_amount_native_usd(a: dict[str, Any], field: str, eff_fx: float) -> tuple[float, float]:
        """Unrounded `(native, usd)` of one money field. TWD accounts are always converted from their native
        amount at the summary's single FX rate, so every breakdown row adds up to the global totals."""
        native = a.get(f"{field}_native")
        usd = float(a.get(f"{field}_usd") or 0.0)
        if str(a.get("currency") or "USD").upper() == "TWD":
            native_f = float(native) if native is not None else usd * eff_fx
            return native_f, native_f / eff_fx
        return (float(native) if native is not None else usd), usd

    @staticmethod
    def build_live_account_breakdown(
        live_accts: list[dict[str, Any]],
        *,
        eff_fx: float,
        total_net_worth_usd: Optional[float],
    ) -> list[dict[str, Any]]:
        """One row per LIVE account for the expandable global net worth panel (same order as `live_accts`).
        An unreadable account keeps its row with `summary_error` set and every amount/count `None`
        (its ledger was never read, so 0 would be a lie). `share_pct` is `None` without a positive total.
        """
        rows: list[dict[str, Any]] = []
        for a in live_accts:
            ccy = str(a.get("currency") or "USD").upper()
            error = a.get("summary_error") or (
                "實盤帳本淨值無法讀取" if a.get("net_worth_usd") is None else None
            )
            row: dict[str, Any] = {
                "account_id": a["account_id"],
                "label": a.get("label") or a["account_id"],
                "market": a.get("market") or ("TW" if ccy == "TWD" else "US"),
                "currency": ccy,
                "connected": bool(a.get("connected")),
                "has_credentials": bool(a.get("has_credentials")),
                "balance_unconfirmed": bool(a.get("balance_unconfirmed")),
                "valuation_uses_cost_fallback": bool(a.get("valuation_uses_cost_fallback")),
                "valuation_stale": bool(a.get("valuation_stale")),
                "valuation_incomplete": bool(a.get("valuation_incomplete")),
                "kill_switch": bool(a.get("kill_switch")),
                "kill_switch_unknown": bool(a.get("kill_switch_unknown")),
                "summary_error": error,
                "net_worth_twd": None,
                "share_pct": None,
            }
            for field in (
                "net_worth",
                "holdings_value",
                "broker_cash",
                "emergency_cash",
                "skimmed_cash_pool",
                "sgov_parked",
            ):
                if error:
                    row[f"{field}_native"] = row[f"{field}_usd"] = None
                    continue
                native, usd = AccountManager._live_amount_native_usd(a, field, eff_fx)
                row[f"{field}_native"] = round(native, 2)
                row[f"{field}_usd"] = round(usd, 2)
                if field == "net_worth":
                    row["net_worth_twd"] = round(native if ccy == "TWD" else usd * eff_fx, 2)
                    if total_net_worth_usd is not None and total_net_worth_usd > 0:
                        row["share_pct"] = round(usd / total_net_worth_usd * 100.0, 1)
            for field in ("positions_count", "active_bots_count", "open_orders_count"):
                row[field] = None if error else int(a.get(field) or 0)
            rows.append(row)
        return rows

    @staticmethod
    def build_global_live_summary_from_accounts(
        accounts: list[dict[str, Any]],
        *,
        all_account_ids: tuple[BrokerType, ...] = ACCOUNT_IDS,
        usd_twd_rate: Optional[float] = None,
    ) -> dict[str, Any]:
        """Aggregate global total investment net worth strictly from LIVE accounts ONLY.
        Simulation accounts (`paper`, `shioaji_sim`) and unactivated non-live stubs (`ibkr`)
        are ALWAYS excluded so simulated balances NEVER contaminate real global net worth!
        """
        live_accts = [a for a in accounts if a.get("is_live") is True]
        included_ids = [str(a["account_id"]) for a in live_accts]
        excluded_sim_ids = [aid for aid in all_account_ids if aid in SIMULATION_ACCOUNT_IDS]
        excluded_non_live_ids = [
            aid for aid in all_account_ids if aid not in LIVE_ACCOUNT_IDS and aid not in SIMULATION_ACCOUNT_IDS
        ]
        fx_val = round(float(usd_twd_rate), 2) if (usd_twd_rate and usd_twd_rate > 0) else None
        eff_fx = fx_val if (fx_val and fx_val > 0) else 32.5

        failed_live = [
            a for a in live_accts if a.get("summary_error") or a.get("net_worth_usd") is None
        ]
        if failed_live:
            reasons = [
                f"{a.get('label') or a.get('account_id')}：{a.get('summary_error') or '實盤帳本淨值無法讀取'}"
                for a in failed_live
            ]
            return {
                "total_net_worth_usd": None,
                "total_net_worth_twd": None,
                "us_live_net_worth_usd": None,
                "tw_live_net_worth_twd": None,
                "total_holdings_value_usd": None,
                "broker_cash_usd": None,
                "emergency_cash_usd": None,
                "skimmed_cash_pool_usd": None,
                "sgov_parked_usd": None,
                "usd_twd_rate": fx_val,
                "accounts_count": len(live_accts),
                "included_account_ids": included_ids,
                "excluded_simulation_account_ids": excluded_sim_ids,
                "excluded_non_live_account_ids": excluded_non_live_ids,
                "valuation_uses_cost_fallback": False,
                "valuation_stale": False,
                "valuation_as_of": None,
                "balance_unconfirmed": False,
                "degraded": True,
                "degraded_reason": "；".join(reasons),
                "live_accounts": AccountManager.build_live_account_breakdown(
                    live_accts, eff_fx=eff_fx, total_net_worth_usd=None
                ),
            }

        us_live_nw_usd = 0.0
        tw_live_nw_twd = 0.0
        total_mv = 0.0
        broker_cash = 0.0
        emerg_cash = 0.0
        skim_cash = 0.0
        sgov_cash = 0.0

        for a in live_accts:
            nw_native, nw_usd = AccountManager._live_amount_native_usd(a, "net_worth", eff_fx)
            if str(a.get("currency") or "USD").upper() == "TWD":
                tw_live_nw_twd += nw_native
            else:
                us_live_nw_usd += nw_usd
            total_mv += AccountManager._live_amount_native_usd(a, "holdings_value", eff_fx)[1]
            broker_cash += AccountManager._live_amount_native_usd(a, "broker_cash", eff_fx)[1]
            emerg_cash += AccountManager._live_amount_native_usd(a, "emergency_cash", eff_fx)[1]
            skim_cash += AccountManager._live_amount_native_usd(a, "skimmed_cash_pool", eff_fx)[1]
            sgov_cash += AccountManager._live_amount_native_usd(a, "sgov_parked", eff_fx)[1]

        us_live_nw_usd = round(us_live_nw_usd, 2)
        tw_live_nw_twd = round(tw_live_nw_twd, 2)
        total_nw = round(us_live_nw_usd + (tw_live_nw_twd / eff_fx), 2)
        total_nw_twd = round((us_live_nw_usd * eff_fx) + tw_live_nw_twd, 0)
        total_mv = round(total_mv, 2)
        broker_cash = round(broker_cash, 2)
        emerg_cash = round(emerg_cash, 2)
        skim_cash = round(skim_cash, 2)
        sgov_cash = round(sgov_cash, 2)

        incomplete_reasons: list[str] = []
        as_of_list: list[str] = []
        for a in live_accts:
            ts_a = str(a.get("valuation_as_of") or "").strip()
            if ts_a:
                as_of_list.append(ts_a)
            if a.get("valuation_incomplete"):
                c_etf = int(a.get("corrupt_etfs_count") or 0)
                label = a.get("label") or a.get("account_id")
                if c_etf > 0:
                    incomplete_reasons.append(f"{label} 含 {c_etf} 筆自組 ETF 帳本異常未計入")
                else:
                    incomplete_reasons.append(f"{label} 部分持倉資料異常未計入")

        # Mark global balance unconfirmed if ALL live accounts are unconfirmed OR any unconfirmed live account
        # contributes a non-zero unverified balance (so confirming TW Live while leaving US Live empty=$0 clears the warning!)
        all_unconfirmed = bool(live_accts) and all(
            bool(a.get("balance_unconfirmed")) for a in live_accts
        )
        any_nonzero_unconfirmed = any(
            bool(a.get("balance_unconfirmed"))
            and abs(
                float(
                    a.get("net_worth_native")
                    if a.get("net_worth_native") is not None
                    else (a.get("net_worth_usd") or 0.0)
                )
            )
            > 0.01
            for a in live_accts
        )

        return {
            "total_net_worth_usd": total_nw,
            "total_net_worth_twd": total_nw_twd,
            "us_live_net_worth_usd": us_live_nw_usd,
            "tw_live_net_worth_twd": tw_live_nw_twd,
            "total_holdings_value_usd": total_mv,
            "broker_cash_usd": broker_cash,
            "emergency_cash_usd": emerg_cash,
            "skimmed_cash_pool_usd": skim_cash,
            "sgov_parked_usd": sgov_cash,
            "usd_twd_rate": fx_val,
            "accounts_count": len(live_accts),
            "included_account_ids": included_ids,
            "excluded_simulation_account_ids": excluded_sim_ids,
            "excluded_non_live_account_ids": excluded_non_live_ids,
            "valuation_uses_cost_fallback": any(
                bool(a.get("valuation_uses_cost_fallback")) for a in live_accts
            ),
            "valuation_stale": any(bool(a.get("valuation_stale")) for a in live_accts),
            "valuation_as_of": min(as_of_list) if as_of_list else None,
            "balance_unconfirmed": bool(all_unconfirmed or any_nonzero_unconfirmed),
            "degraded": bool(incomplete_reasons),
            "degraded_reason": "；".join(incomplete_reasons),
            "live_accounts": AccountManager.build_live_account_breakdown(
                live_accts,
                eff_fx=eff_fx,
                # A partially unreadable ledger understates the total, so shares would be misleading
                total_net_worth_usd=None if incomplete_reasons else total_nw,
            ),
        }

    def get_cached_usd_twd_rate(self) -> float:
        """R2 P3-7: Zero-network unified USD/TWD FX rate across all market data providers."""
        best_ts = 0.0
        best_fx = 32.5
        for md in (
            self.live_market_data,
            self.live_market_data_tw,
            self.paper_market_data,
            self.paper_market_data_tw,
        ):
            ts, fx = md._fx_cache
            if fx > 20.0 and (ts > best_ts or (best_ts == 0.0 and md is self.live_market_data)):
                best_ts = ts
                best_fx = fx
        return round(float(best_fx), 2)

    def get_global_live_portfolio_summary(
        self,
        per_account_timeout_sec: float = 2.0,
        precomputed_live_summaries: Optional[dict[BrokerType, dict[str, Any]]] = None,
    ) -> dict[str, Any]:
        """Load ONLY live accounts (bounded per-account timeout) and return real-only global net worth."""
        live_ids = [aid for aid in ACCOUNT_IDS if aid in LIVE_ACCOUNT_IDS]
        live_summaries = self._load_account_summaries_bounded(
            live_ids,
            per_account_timeout_sec=per_account_timeout_sec,
            precomputed=precomputed_live_summaries,
        )
        return self.build_global_live_summary_from_accounts(
            live_summaries,
            all_account_ids=ACCOUNT_IDS,
            usd_twd_rate=self.get_cached_usd_twd_rate(),
        )

    @staticmethod
    def _persist_kill_switch_with_retry(
        acct: AccountContext, enabled: bool, retries: int = 3
    ) -> tuple[bool, Optional[str]]:
        last_err: Optional[str] = None
        for attempt in range(max(retries, 1)):
            try:
                if enabled:
                    # Guard under _kill_latch_lock so a late timed-out persist thread NEVER re-enables kill after explicit release!
                    ok_p, _, perr = acct.engine.ensure_kill_latch_persisted()
                    if ok_p:
                        return True, None
                    last_err = perr
                else:
                    acct.engine.release_kill_switch_atomic()
                    return True, None
            except Exception as exc:
                last_err = str(exc)
            if attempt + 1 < retries:
                time.sleep(0.05 * (attempt + 1))
        return False, last_err or "unknown error"

    def kill_all_accounts(
        self,
        include_paper: bool = False,
        cancel_timeout_sec: float = 15.0,
    ) -> dict[str, Any]:
        """P1-1 / P1-2 (Round 3): Instant Live-first in-memory latch + FULLY PARALLEL per-account save & cancel!
        - Phase 1: IMMEDIATELY engage lock-free `_emergency_kill_latch=True` on ALL targets (Live first!).
        - Phase 2: Launch BOTH DB persist (`_persist_one`) AND broker cancellation (`_cancel_one`) IN PARALLEL
          for ALL targets simultaneously! Live's cancellations start IMMEDIATELY without ever waiting for
          sim's SQLite DB OR even waiting for Live's own DB save!
        - Bounded wait (`cancel_timeout_sec`) with `shutdown(wait=False)`: any timed-out or failed persist
          is counted in `failed_persist_accounts` & `total_failed >= 1`, and background monitor automatically
          retries persisting the kill flag until SQLite recovers (P2-2)!
        """
        base_order: tuple[BrokerType, ...] = (
            "shioaji_live",
            "shioaji_tw_live",
            "shioaji_sim",
            "shioaji_tw_sim",
            "ibkr",
        )
        targets: tuple[BrokerType, ...] = (
            base_order + ("paper", "paper_tw") if include_paper else base_order
        )
        results: dict[str, dict[str, Any]] = {}
        failed_persist_accounts: list[str] = []

        # Phase 1: Instant lock-free in-memory kill latch for ALL targets (Live first!)
        for acct_id in targets:
            self._accounts[acct_id].engine.set_emergency_kill_latch(True)
            results[acct_id] = {
                "kill_switch": True,
                "kill_switch_persisted": False,
                "kill_switch_in_memory_latched": True,
                "cancelled": 0,
                "cancel_pending": 0,
                "failed": 0,
            }

        # Phase 2: Run BOTH DB persist AND broker cancel IN PARALLEL across ALL targets (Live submitted first!)
        def _persist_one(acct_id: BrokerType) -> tuple[BrokerType, bool, Optional[str]]:
            acct = self._accounts[acct_id]
            ok_db, err_msg = self._persist_kill_switch_with_retry(acct, True, retries=3)
            return acct_id, ok_db, err_msg

        def _cancel_one(acct_id: BrokerType) -> tuple[BrokerType, dict[str, Any]]:
            acct = self._accounts[acct_id]
            try:
                summary = acct.engine.emergency_cancel_all_open_orders(
                    "跨帳號一鍵緊急全停：自動撤銷所有在途掛單釋放圈存資金"
                )
                return acct_id, summary
            except Exception as exc:
                logger.exception("Phase 2 emergency_cancel_all_open_orders failed for %s", acct_id)
                return acct_id, {
                    "cancelled": 0,
                    "cancel_pending": 0,
                    "failed": 1,
                    "error": f"撤單流程異常：{exc}",
                }

        def _append_err(entry: dict[str, Any], msg: str) -> None:
            prev_err = entry.get("error")
            entry["error"] = f"{prev_err}；{msg}" if prev_err else msg

        total_cancelled = 0
        total_pending = 0
        total_failed = 0
        errors: dict[str, str] = {}
        pool = ThreadPoolExecutor(max_workers=len(targets) * 2)
        try:
            # Submit cancellations FIRST (Live first!), then persists concurrently — zero cross-account blocking!
            cancel_futs = {pool.submit(_cancel_one, aid): aid for aid in targets}
            persist_futs = {pool.submit(_persist_one, aid): aid for aid in targets}
            all_futs = list(cancel_futs.keys()) + list(persist_futs.keys())
            done, not_done = cf_wait(all_futs, timeout=max(float(cancel_timeout_sec), 0.1))

            for fut, aid in persist_futs.items():
                entry = results[aid]
                if fut in done:
                    try:
                        _, ok_db, err_msg = fut.result()
                    except Exception as exc:
                        ok_db, err_msg = False, str(exc)
                    if ok_db:
                        entry["kill_switch_persisted"] = True
                    else:
                        logger.error("Kill-switch persist failed for %s after retries: %s", aid, err_msg)
                        failed_persist_accounts.append(aid)
                        entry["kill_switch_persisted"] = False
                        entry["failed"] = int(entry.get("failed", 0)) + 1
                        _append_err(
                            entry,
                            f"寫入資料庫急停旗標失敗（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）：{err_msg}",
                        )
                else:
                    logger.error("Kill-switch persist timed out for %s after %.1fs", aid, cancel_timeout_sec)
                    failed_persist_accounts.append(aid)
                    entry["kill_switch_persisted"] = False
                    entry["failed"] = int(entry.get("failed", 0)) + 1
                    _append_err(
                        entry,
                        "寫入資料庫急停旗標逾時（已啟用記憶體緊急鎖阻斷新單，背景將持續重試寫入）",
                    )

            for fut, aid in cancel_futs.items():
                entry = results[aid]
                if fut in done:
                    try:
                        _, summary = fut.result()
                    except Exception as exc:
                        summary = {
                            "cancelled": 0,
                            "cancel_pending": 0,
                            "failed": 1,
                            "error": f"撤單流程異常：{exc}",
                        }
                    entry["cancelled"] = int(summary.get("cancelled", 0))
                    entry["cancel_pending"] = int(summary.get("cancel_pending", 0))
                    entry["failed"] = int(entry.get("failed", 0)) + int(summary.get("failed", 0))
                    if summary.get("error"):
                        _append_err(entry, str(summary["error"]))
                else:
                    entry["failed"] = int(entry.get("failed", 0)) + 1
                    _append_err(entry, "撤單等待逾時（該帳號已啟用急停鎖定，背景仍持續撤單）")
        finally:
            pool.shutdown(wait=False)

        for aid in targets:
            entry = results[aid]
            if int(entry.get("failed", 0)) > 0 and not entry.get("error"):
                entry["error"] = f"有 {int(entry['failed'])} 筆在途委託撤單失敗，" + (
                    "請重新整理確認紙上模擬委託狀態" if aid in PAPER_ACCOUNT_IDS else "請立即登入券商 App 手動確認"
                )
            if entry.get("error"):
                errors[aid] = str(entry["error"])
            total_cancelled += int(entry.get("cancelled", 0))
            total_pending += int(entry.get("cancel_pending", 0))
            total_failed += int(entry.get("failed", 0))

        return {
            "ok": len(errors) == 0 and len(failed_persist_accounts) == 0 and total_failed == 0,
            "include_paper": include_paper,
            "total_cancelled": total_cancelled,
            "total_cancel_pending": total_pending,
            "total_failed": total_failed,
            "failed_persist_accounts": failed_persist_accounts,
            "errors": errors,
            "accounts": results,
        }

    def shutdown(self) -> None:
        """Cleanly disconnect all broker sessions and summary executors on application shutdown."""
        with self._summary_lock:
            for ex in self._summary_executors.values():
                try:
                    ex.shutdown(wait=False)
                except Exception:
                    pass
            self._summary_executors.clear()
            self._summary_running.clear()
            self._summary_queued.clear()
        for acct in self._accounts.values():
            try:
                acct.engine.broker.disconnect()
            except Exception:
                logger.exception("Error disconnecting broker for account %s", acct.account_id)
