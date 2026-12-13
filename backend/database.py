"""SQLite persistence layer with mode-isolated ledgers, BEGIN IMMEDIATE atomicity, and encrypted external secrets."""

from __future__ import annotations

import json
import logging
import math
import sqlite3
import threading
import time
import uuid
from contextlib import contextmanager
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Iterator, Optional

logger = logging.getLogger(__name__)


class CorruptRowError(RuntimeError):
    """Raised when a persisted SQLite row exists on disk but fails JSON/Pydantic validation."""

    def __init__(self, table: str, row_id: str, cause: Exception, label: str = "") -> None:
        self.table = table
        self.row_id = row_id
        self.label = label
        self.cause = cause
        super().__init__(f"Corrupt row in {table} id={row_id} ({label}): {cause}")

from .engine.market_hours import effective_market_date_from_iso
from .models import (
    AppSettings,
    BotConfig,
    BrokerType,
    CashflowEntry,
    CurrencyType,
    CustomETF,
    ManualPosition,
    ManualRealizedPnLEntry,
    MarketType,
    OrderRecord,
    PendingSignal,
    PoolAllocation,
    QueuedCompensationOrder,
)
from .secrets_store import (
    BROKER_SECRET_FIELDS,
    GLOBAL_SECRET_FIELDS,
    SECRET_FIELDS,
    SecretsStore,
)

ACCOUNT_IDS: tuple[BrokerType, ...] = (
    "paper",
    "shioaji_sim",
    "shioaji_live",
    "ibkr",
    "paper_tw",
    "shioaji_tw_sim",
    "shioaji_tw_live",
)
PAPER_ACCOUNT_IDS: frozenset[BrokerType] = frozenset({"paper", "paper_tw"})
SIMULATION_ACCOUNT_IDS: frozenset[BrokerType] = frozenset(
    {"paper", "shioaji_sim", "paper_tw", "shioaji_tw_sim"}
)
LIVE_ACCOUNT_IDS: frozenset[BrokerType] = frozenset({"shioaji_live", "shioaji_tw_live"})
TW_ACCOUNT_IDS: frozenset[BrokerType] = frozenset(
    {"paper_tw", "shioaji_tw_sim", "shioaji_tw_live"}
)
US_ACCOUNT_IDS: frozenset[BrokerType] = frozenset(
    {"paper", "shioaji_sim", "shioaji_live", "ibkr"}
)
SHIOAJI_SIM_ACCOUNT_IDS: frozenset[BrokerType] = frozenset({"shioaji_sim", "shioaji_tw_sim"})
SHIOAJI_ACCOUNT_IDS: frozenset[BrokerType] = frozenset(
    {"shioaji_sim", "shioaji_live", "shioaji_tw_sim", "shioaji_tw_live"}
)

ACCOUNT_MARKETS: dict[BrokerType, MarketType] = {
    "paper": "US",
    "shioaji_sim": "US",
    "shioaji_live": "US",
    "ibkr": "US",
    "paper_tw": "TW",
    "shioaji_tw_sim": "TW",
    "shioaji_tw_live": "TW",
}

ACCOUNT_CURRENCIES: dict[BrokerType, CurrencyType] = {
    "paper": "USD",
    "shioaji_sim": "USD",
    "shioaji_live": "USD",
    "ibkr": "USD",
    "paper_tw": "TWD",
    "shioaji_tw_sim": "TWD",
    "shioaji_tw_live": "TWD",
}


def account_market(mode: str) -> MarketType:
    return ACCOUNT_MARKETS.get(mode, "US")  # type: ignore[arg-type]


def account_currency(mode: str) -> CurrencyType:
    return ACCOUNT_CURRENCIES.get(mode, "USD")  # type: ignore[arg-type]


LEGACY_EMERGENCY_PLACEHOLDER_USD = 23127.0


def default_pools_for_account(mode: str) -> PoolAllocation:
    """Starting pools for a brand-new account ledger.
    Simulated cash is an allowlist (`SIMULATION_ACCOUNT_IDS`): every other account, including any account
    type added later, starts at 0 and unconfirmed so fake money can never reach a real-money ledger.
    """
    if mode not in SIMULATION_ACCOUNT_IDS:
        return PoolAllocation(
            total_capital_usd=0.0,
            emergency_cash_usd=0.0,
            broker_cash_usd=0.0,
            skimmed_cash_pool_usd=0.0,
            sgov_parked_usd=0.0,
            balance_confirmed=False,
        )
    if mode in TW_ACCOUNT_IDS:
        return PoolAllocation(
            total_capital_usd=1_000_000.0,
            emergency_cash_usd=300_000.0,
            broker_cash_usd=700_000.0,
            skimmed_cash_pool_usd=0.0,
            sgov_parked_usd=0.0,
            balance_confirmed=True,
        )
    return PoolAllocation(balance_confirmed=True)


def is_pools_unconfirmed(
    pools: PoolAllocation,
    *,
    is_simulation: bool,
    positions_count: int = 0,
    has_credentials: bool = False,
) -> bool:
    """P2-4 / R2 P2-4 & P3-6: True when a non-simulation account has never had its cash balances explicitly
    confirmed or edited by the user (either `balance_confirmed=False`, or a legacy untouched `$23,127`
    default DB row). Saving API keys or holding shares NEVER silently confirms unverified bank/broker cash!
    """
    _ = (positions_count, has_credentials)  # intentionally unused — neither confirms cash reserves
    if is_simulation:
        return False
    if pools.balance_confirmed is True:
        return False
    if pools.balance_confirmed is False:
        return True
    return (
        int(pools.version or 1) <= 1
        and float(pools.broker_cash_usd or 0.0) == 0.0
        and float(pools.sgov_parked_usd or 0.0) == 0.0
        and float(pools.skimmed_cash_pool_usd or 0.0) == 0.0
        and abs(float(pools.emergency_cash_usd or 0.0) - LEGACY_EMERGENCY_PLACEHOLDER_USD) < 0.01
    )


DEFAULT_ACCOUNT_LABELS: dict[BrokerType, str] = {
    "paper": "美股紙上模擬",
    "shioaji_sim": "永豐美股模擬",
    "shioaji_live": "永豐美股實盤",
    "ibkr": "IBKR",
    "paper_tw": "台股紙上模擬",
    "shioaji_tw_sim": "永豐台股模擬",
    "shioaji_tw_live": "永豐台股實盤",
}

GLOBAL_SETTING_FIELDS: tuple[str, ...] = (
    "color_scheme",
    "default_currency",
    "telegram_bot_token",
    "telegram_chat_id",
    "access_pin",
    "access_pin_hash",
)

ACCOUNT_SETTING_FIELDS: tuple[str, ...] = (
    "broker_type",
    "account_label",
    "kill_switch",
    "fee_rate_pct",
    "monthly_fee_cap_usd",
    "overflow_fee_rate_pct",
    "overflow_min_fee_usd",
    "taf_fee_per_share_usd",
    "taf_max_fee_usd",
    "sec_fee_rate_per_million",
    "tw_fee_discount",
    "tw_odd_lot_min_fee_twd",
    "tw_common_lot_min_fee_twd",
    "tw_stock_tax_rate_pct",
    "tw_etf_tax_rate_pct",
    "open_buffer_minutes",
    "max_buy_gap_chase_pct",
    "max_sell_gap_drop_pct",
    "protect_sell_avg_cost",
    "enforce_rth_in_paper",
    "proximity_stage_pct",
    "proximity_withdraw_pct",
    "approach_alert_pct",
    "velocity_guard_enabled",
    "velocity_threshold_pct",
    "velocity_window_minutes",
    "velocity_reversal_pct",
    "velocity_cooldown_minutes",
    "reconcile_interval_minutes",
    "cash_reconcile_tolerance_usd",
    "auto_sync_broker_cash",
    "strict_live_balance_check",
    "block_buy_on_cash_mismatch",
    "protect_active_bot_reserve",
    "buy_cash_buffer_pct",
    "shioaji_api_key",
    "shioaji_secret_key",
    "shioaji_ca_path",
    "shioaji_ca_password",
    "shioaji_person_id",
    "shioaji_simulation",
)

_TRADING_TABLES: tuple[str, ...] = (
    "bots",
    "pending_signals",
    "orders",
    "order_fills",
    "cashflow_ledger",
    "manual_positions",
    "manual_realized_pnl",
    "compensation_queue",
)

_PAPER_MIGRATION_KV_KEYS: tuple[str, ...] = (
    "pools",
    "demo_seeded_once",
    "velocity_guard_state",
)

# Terminal statuses (`expired` = DAY/ROD order closed by the engine after the session close)
TERMINAL_ORDER_STATUSES: tuple[str, ...] = ("filled", "cancelled", "rejected", "expired")

OPEN_ORDER_STATUSES: tuple[str, ...] = (
    "pending_submit",
    "submitted",
    "partially_filled",
    "cancel_pending",
    "unknown",
)

# P0-5: `needs_review` orders MUST ALSO keep cash/shares reserved until explicitly resolved!
RESERVED_ORDER_STATUSES: tuple[str, ...] = OPEN_ORDER_STATUSES + ("needs_review",)


def utc_now_iso() -> str:
    return datetime.now(timezone.utc).isoformat()


class Database:
    """Thread-safe SQLite store with:
    - Global config DB (`grid_trader.db`) for cross-account settings (theme, currency, PIN, Telegram, active account)
    - Physically separate trading ledger DB per account (`paper`, `shioaji_sim`, `shioaji_live`, `ibkr`)
    - Per-account isolated settings (`kill_switch`, fees, risk rules, label) and scoped encrypted credentials
    - Re-entrant `with db.atomic():` BEGIN IMMEDIATE transaction support
    - Unique `order_fills` table for crash-safe fill deduplication & accurate monthly volume
    """

    def __init__(
        self,
        db_path: str | Path,
        fixed_mode: Optional[BrokerType] = None,
        shared_secrets_store: Optional[SecretsStore] = None,
        shared_mem_conns: Optional[dict[str, sqlite3.Connection]] = None,
    ) -> None:
        if fixed_mode is not None and fixed_mode not in ACCOUNT_IDS:
            raise ValueError(f"不支援的帳號模式：{fixed_mode}")
        raw = str(db_path)
        self._is_memory = raw == ":memory:"
        self.db_path = Path(raw)
        self.config_db_path = self.db_path
        if not self._is_memory:
            self.db_path.parent.mkdir(parents=True, exist_ok=True)
        self._lock = threading.RLock()
        self._local = threading.local()
        self._mem_conns: dict[str, sqlite3.Connection] = (
            shared_mem_conns if shared_mem_conns is not None else {}
        )
        self._initialized_paths: set[str] = set()
        self._fixed_mode: Optional[BrokerType] = fixed_mode
        self.secrets_store = shared_secrets_store or SecretsStore(
            data_dir=Path(".") if self._is_memory else self.config_db_path.parent,
            in_memory=self._is_memory,
        )
        self._active_mode: BrokerType = fixed_mode or "paper"

        # Init global config schema first, run one-time legacy migration, then init active account schema
        self._init_schema_for(self._config_key())
        self._migrate_legacy_paper_if_needed()
        if fixed_mode is None:
            self._active_mode = self.get_active_account_id()
        self._init_schema_for(self._ledger_key(self._active_mode))

    @property
    def active_mode(self) -> BrokerType:
        return self._active_mode

    @property
    def fixed_mode(self) -> Optional[BrokerType]:
        return self._fixed_mode

    def _config_key(self) -> str:
        return ":memory:config" if self._is_memory else str(self.config_db_path)

    def _ledger_path_for(self, mode: BrokerType) -> Path:
        return self.config_db_path.with_name(
            f"{self.config_db_path.stem}_{mode}{self.config_db_path.suffix}"
        )

    def get_ledger_filename(self, mode: Optional[BrokerType] = None) -> str:
        m = mode or self._active_mode
        if self._is_memory:
            return f":memory:{m}"
        return self._ledger_path_for(m).name

    def _ledger_key(self, mode: Optional[BrokerType] = None) -> str:
        m = mode or self._active_mode
        if self._is_memory:
            return f":memory:{m}"
        return str(self._ledger_path_for(m))

    def set_active_mode(self, mode: BrokerType) -> None:
        """Switch active trading ledger partition (blocked if this Database instance is bound to fixed_mode)."""
        if mode not in ACCOUNT_IDS:
            raise ValueError(f"不支援的帳號模式：{mode}")
        with self._lock:
            if self._fixed_mode is not None and mode != self._fixed_mode:
                raise RuntimeError(
                    f"此資料庫實例已綁定為帳號 {self._fixed_mode}，禁止切換至 {mode}"
                )
            self._active_mode = mode
            self._init_schema_for(self._ledger_key(mode))

    def _migrate_legacy_paper_if_needed(self) -> None:
        """One-time atomic migration: move pre-v2 Paper tables stored in `grid_trader.db` into `grid_trader_paper.db`
        and seed legacy per-account settings into the legacy active mode's isolated DB.
        """
        if self._is_memory:
            return
        with self._config_tx() as cfg_conn:
            done_row = cfg_conn.execute(
                "SELECT value FROM kv_store WHERE key = 'paper_migrated_v2'"
            ).fetchone()
            if done_row and str(done_row["value"]) == "1":
                return

            now = utc_now_iso()
            legacy_settings_row = cfg_conn.execute(
                "SELECT value FROM kv_store WHERE key = 'settings'"
            ).fetchone()
            legacy_mode: BrokerType = "paper"
            legacy_raw: dict = {}
            legacy_acct_seed: dict = {}
            if legacy_settings_row:
                # P1-5: Parse raw JSON FIRST so a single invalid/stale field can NEVER silently reset broker_type to 'paper'!
                try:
                    parsed_raw = json.loads(legacy_settings_row["value"])
                    if isinstance(parsed_raw, dict):
                        legacy_raw = parsed_raw
                except Exception:
                    legacy_raw = {}

                raw_bt = str(legacy_raw.get("broker_type") or "").strip()
                if raw_bt in ACCOUNT_IDS:
                    legacy_mode = raw_bt  # type: ignore[assignment]

                # Validate as AppSettings if possible; otherwise salvage each valid account field individually (always preserving kill_switch!)
                try:
                    validated = AppSettings.model_validate(legacy_raw)
                    for f in ACCOUNT_SETTING_FIELDS:
                        if f not in SECRET_FIELDS:
                            legacy_acct_seed[f] = getattr(validated, f)
                except Exception:
                    defaults = AppSettings().model_dump()
                    for f in ACCOUNT_SETTING_FIELDS:
                        if f in SECRET_FIELDS:
                            continue
                        if f in legacy_raw:
                            try:
                                probe = dict(defaults)
                                probe[f] = legacy_raw[f]
                                validated_one = AppSettings.model_validate(probe)
                                legacy_acct_seed[f] = getattr(validated_one, f)
                            except Exception:
                                legacy_acct_seed[f] = defaults[f]
                        else:
                            legacy_acct_seed[f] = defaults[f]
                    if legacy_raw.get("kill_switch") is True:
                        legacy_acct_seed["kill_switch"] = True

            # Record legacy unscoped secret owner once so unscoped pre-v2 secrets never leak across accounts
            owner_row = cfg_conn.execute(
                "SELECT value FROM kv_store WHERE key = 'legacy_secrets_owner_mode'"
            ).fetchone()
            if not owner_row:
                cfg_conn.execute(
                    """
                    INSERT INTO kv_store(key, value, updated_at)
                    VALUES ('legacy_secrets_owner_mode', ?, ?)
                    ON CONFLICT(key) DO NOTHING
                    """,
                    (legacy_mode, now),
                )

            # P1-5 / P2-5: If pre-v2 was in Paper mode with stored OR env-only unscoped Shioaji credentials,
            # flag UI to prompt assigning them explicitly under `shioaji_sim` or `shioaji_live`!
            has_legacy_plaintext_broker = any(
                bool(str(legacy_raw.get(f) or "").strip()) for f in BROKER_SECRET_FIELDS
            )
            if legacy_mode == "paper" and (
                has_legacy_plaintext_broker
                or self.secrets_store.has_legacy_unscoped_broker_secrets()
                or self.secrets_store.has_legacy_unscoped_env_broker_secrets()
            ):
                cfg_conn.execute(
                    """
                    INSERT INTO kv_store(key, value, updated_at)
                    VALUES ('legacy_credentials_need_assignment', '1', ?)
                    ON CONFLICT(key) DO UPDATE SET value = '1', updated_at = excluded.updated_at
                    """,
                    (now,),
                )

            # Check if legacy config DB contains any Paper trading tables/KV to migrate
            has_legacy_trading = False
            for tbl in _TRADING_TABLES:
                cnt = cfg_conn.execute(f"SELECT COUNT(1) AS c FROM {tbl}").fetchone()["c"]
                if cnt > 0:
                    has_legacy_trading = True
                    break
            if not has_legacy_trading:
                placeholders = ",".join("?" for _ in _PAPER_MIGRATION_KV_KEYS)
                kv_cnt = cfg_conn.execute(
                    f"SELECT COUNT(1) AS c FROM kv_store WHERE key IN ({placeholders})",
                    _PAPER_MIGRATION_KV_KEYS,
                ).fetchone()["c"]
                has_legacy_trading = kv_cnt > 0

            if has_legacy_trading:
                paper_key = self._ledger_key("paper")
                self._init_schema_for(paper_key)
                p_conn = self._open_conn(paper_key)
                try:
                    p_conn.execute("BEGIN IMMEDIATE")
                    paper_already_has_data = any(
                        p_conn.execute(f"SELECT COUNT(1) AS c FROM {tbl}").fetchone()["c"] > 0
                        for tbl in _TRADING_TABLES
                    )
                    if not paper_already_has_data:
                        for tbl in _TRADING_TABLES:
                            cols = [r["name"] for r in cfg_conn.execute(f"PRAGMA table_info({tbl})").fetchall()]
                            if not cols:
                                continue
                            col_list = ", ".join(cols)
                            q_marks = ", ".join("?" for _ in cols)
                            rows = cfg_conn.execute(f"SELECT {col_list} FROM {tbl}").fetchall()
                            for r in rows:
                                p_conn.execute(
                                    f"INSERT OR IGNORE INTO {tbl}({col_list}) VALUES ({q_marks})",
                                    tuple(r[c] for c in cols),
                                )
                        placeholders = ",".join("?" for _ in _PAPER_MIGRATION_KV_KEYS)
                        kv_rows = cfg_conn.execute(
                            f"SELECT key, value, updated_at FROM kv_store WHERE key IN ({placeholders})",
                            _PAPER_MIGRATION_KV_KEYS,
                        ).fetchall()
                        for kr in kv_rows:
                            p_conn.execute(
                                """
                                INSERT OR IGNORE INTO kv_store(key, value, updated_at)
                                VALUES (?, ?, ?)
                                """,
                                (kr["key"], kr["value"], kr["updated_at"]),
                            )
                    p_conn.execute("COMMIT")
                except Exception:
                    if p_conn.in_transaction:
                        p_conn.execute("ROLLBACK")
                    raise
                finally:
                    self._close_conn(p_conn)

            # P1-5: Propagate legacy kill_switch & risk/fee settings to ALL accounts on first v1 -> v2 upgrade
            # so an active emergency kill_switch=True or configured risk caps are NEVER silently dropped on Live!
            if legacy_acct_seed:
                for target_acct in ACCOUNT_IDS:
                    acct_key = self._ledger_key(target_acct)
                    self._init_schema_for(acct_key)
                    a_conn = self._open_conn(acct_key)
                    try:
                        a_conn.execute("BEGIN IMMEDIATE")
                        existing_acct = a_conn.execute(
                            "SELECT value FROM kv_store WHERE key = 'account_settings'"
                        ).fetchone()
                        if not existing_acct:
                            acct_payload = dict(legacy_acct_seed)
                            acct_payload["broker_type"] = target_acct
                            acct_payload["shioaji_simulation"] = target_acct in SHIOAJI_SIM_ACCOUNT_IDS
                            if target_acct != legacy_mode:
                                acct_payload["account_label"] = ""
                            a_conn.execute(
                                """
                                INSERT INTO kv_store(key, value, updated_at)
                                VALUES ('account_settings', ?, ?)
                                ON CONFLICT(key) DO NOTHING
                                """,
                                (json.dumps(acct_payload, ensure_ascii=False), now),
                            )
                        a_conn.execute("COMMIT")
                    except Exception:
                        if a_conn.in_transaction:
                            a_conn.execute("ROLLBACK")
                        raise
                    finally:
                        self._close_conn(a_conn)

            cfg_conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES ('paper_migrated_v2', '1', ?)
                ON CONFLICT(key) DO UPDATE SET value = '1', updated_at = excluded.updated_at
                """,
                (now,),
            )

    def get_active_account_id(self) -> BrokerType:
        """Read persisted default foreground account ID from global config DB."""
        raw = (self.get_config_kv("active_account_id") or "").strip()
        if raw in ACCOUNT_IDS:
            return raw  # type: ignore[return-value]
        with self._config_tx() as conn:
            row = conn.execute(
                "SELECT value FROM kv_store WHERE key = 'settings'"
            ).fetchone()
            if row:
                try:
                    parsed = json.loads(row["value"])
                    bt = str(parsed.get("broker_type") or "").strip()
                    if bt in ACCOUNT_IDS:
                        return bt  # type: ignore[return-value]
                except Exception:
                    pass
        return "paper"

    def set_active_account_id(self, mode: BrokerType) -> None:
        """Persist default foreground account ID in global config DB (also syncs legacy settings.broker_type)."""
        if mode not in ACCOUNT_IDS:
            raise ValueError(f"不支援的帳號模式：{mode}")
        now = utc_now_iso()
        with self._config_tx() as conn:
            conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES ('active_account_id', ?, ?)
                ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                """,
                (mode, now),
            )
            row = conn.execute("SELECT value FROM kv_store WHERE key = 'settings'").fetchone()
            if row:
                try:
                    data = json.loads(row["value"])
                except Exception:
                    data = {}
            else:
                data = {}
            data["broker_type"] = mode
            conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES ('settings', ?, ?)
                ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                """,
                (json.dumps(data, ensure_ascii=False), now),
            )

    def has_active_trading_state(self) -> bool:
        """P2-3 / P2-4: Fail-CLOSED check — True if this account DB has ANY:
        - open / needs_review / tentative-fill-price orders, OR recent 5-day cancelled/rejected orders needing late-fill sync
        - queued / resting_limit / processing compensations
        - active bots or bots with shares
        - manual positions with shares
        - OR any corrupt/unparseable bot or manual_position row (fail CLOSED so monitoring never silently drops!)
        """
        cutoff_iso = (datetime.now(timezone.utc) - timedelta(days=5)).isoformat()
        placeholders = ",".join("?" for _ in RESERVED_ORDER_STATUSES)
        with self._tx() as conn:
            if conn.execute(
                f"""
                SELECT 1 FROM orders
                WHERE status IN ({placeholders})
                   OR json_extract(data, '$.tentative_fill_price') IN (1, 'true')
                   OR (
                       status IN ('cancelled', 'rejected', 'expired')
                       AND broker_order_id != ''
                       AND COALESCE(json_extract(data, '$.updated_at'), created_at) >= ?
                   )
                LIMIT 1
                """,
                (*RESERVED_ORDER_STATUSES, cutoff_iso),
            ).fetchone():
                return True
            if conn.execute(
                "SELECT 1 FROM compensation_queue WHERE status IN ('queued', 'resting_limit', 'processing') LIMIT 1"
            ).fetchone():
                return True
            bot_rows = conn.execute("SELECT id, data FROM bots").fetchall()
            for r in bot_rows:
                try:
                    b = BotConfig.model_validate_json(r["data"])
                    if b.total_shares > 0 or (not b.is_paused and b.status != "paused"):
                        return True
                except Exception:
                    logger.warning(
                        "Corrupt bot row %s in account %s — failing CLOSED (treating account as active)",
                        r["id"],
                        self._active_mode,
                    )
                    return True
            mp_rows = conn.execute("SELECT symbol, data FROM manual_positions").fetchall()
            for r in mp_rows:
                try:
                    mp = ManualPosition.model_validate_json(r["data"])
                    if mp.shares > 0:
                        return True
                except Exception:
                    logger.warning(
                        "Corrupt manual_position row %s in account %s — failing CLOSED (treating account as active)",
                        r["symbol"],
                        self._active_mode,
                    )
                    return True
            etf_rows = conn.execute("SELECT id, data FROM custom_etfs").fetchall()
            for r in etf_rows:
                try:
                    etf = CustomETF.model_validate_json(r["data"])
                    if any(c.shares > 0 for c in etf.constituents):
                        return True
                except Exception:
                    logger.warning(
                        "Corrupt custom_etf row %s in account %s — failing CLOSED (treating account as active)",
                        r["id"],
                        self._active_mode,
                    )
                    return True
        return False

    def _open_conn(self, key: str) -> sqlite3.Connection:
        if self._is_memory:
            conn = self._mem_conns.get(key)
            if conn is None:
                conn = sqlite3.connect(
                    ":memory:",
                    timeout=30.0,
                    check_same_thread=False,
                    isolation_level=None,
                )
                conn.row_factory = sqlite3.Row
                self._mem_conns[key] = conn
            return conn
        conn = sqlite3.connect(
            key,
            timeout=10.0,
            check_same_thread=False,
            isolation_level=None,
        )
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA busy_timeout = 8000")
        return conn

    def _close_conn(self, conn: sqlite3.Connection) -> None:
        if not self._is_memory:
            conn.close()

    @staticmethod
    def _begin_immediate_with_retry(
        conn: sqlite3.Connection,
        max_attempts: int = 3,
        total_budget_sec: float = 24.0,
    ) -> None:
        """R1-P2-4: Self-recover from transient SQLite lock/busy spikes under ONE bounded total deadline (<=24s)."""
        delays = (0.03, 0.08, 0.15)
        deadline = time.monotonic() + max(float(total_budget_sec), 1.0)
        for attempt in range(max_attempts):
            try:
                conn.execute("BEGIN IMMEDIATE")
                return
            except sqlite3.OperationalError as exc:
                msg = str(exc).lower()
                is_transient = ("locked" in msg) or ("busy" in msg)
                remaining = deadline - time.monotonic()
                if not is_transient or attempt >= max_attempts - 1 or remaining <= 0.05:
                    raise
                time.sleep(min(delays[min(attempt, len(delays) - 1)], remaining))

    @contextmanager
    def atomic(self) -> Iterator[sqlite3.Connection]:
        """Single BEGIN IMMEDIATE transaction across multiple repository calls on the active trading DB."""
        with self._lock:
            depth = getattr(self._local, "tx_depth", 0)
            key = self._ledger_key()
            if depth > 0 and getattr(self._local, "tx_key", None) == key:
                self._local.tx_depth = depth + 1
                try:
                    yield self._local.tx_conn
                finally:
                    self._local.tx_depth = depth
                return

            self._init_schema_for(key)
            conn = self._open_conn(key)
            started = False
            try:
                # P1-16: Execute BEGIN IMMEDIATE INSIDE try and only set thread-local tx state AFTER it succeeds!
                self._begin_immediate_with_retry(conn)
                started = True
                self._local.tx_conn = conn
                self._local.tx_key = key
                self._local.tx_depth = 1
                yield conn
                conn.execute("COMMIT")
            except Exception:
                if started:
                    try:
                        conn.execute("ROLLBACK")
                    except Exception:
                        pass
                raise
            finally:
                if started:
                    self._local.tx_depth = 0
                    self._local.tx_conn = None
                    self._local.tx_key = None
                self._close_conn(conn)

    @contextmanager
    def _tx(self) -> Iterator[sqlite3.Connection]:
        """Thread-safe trading DB transaction; joins enclosing `atomic()` block if active."""
        with self._lock:
            key = self._ledger_key()
            if (
                getattr(self._local, "tx_depth", 0) > 0
                and getattr(self._local, "tx_key", None) == key
                and getattr(self._local, "tx_conn", None) is not None
            ):
                yield self._local.tx_conn
                return

            self._init_schema_for(key)
            conn = self._open_conn(key)
            started = False
            try:
                self._begin_immediate_with_retry(conn)
                started = True
                yield conn
                conn.execute("COMMIT")
            except Exception:
                if started:
                    try:
                        conn.execute("ROLLBACK")
                    except Exception:
                        pass
                raise
            finally:
                self._close_conn(conn)

    @contextmanager
    def _config_tx(self) -> Iterator[sqlite3.Connection]:
        """Transaction on the global config DB (independent from active trading DB)."""
        with self._lock:
            key = self._config_key()
            # If paper mode is active and we are inside atomic() on the same DB file, reuse tx_conn
            if (
                getattr(self._local, "tx_depth", 0) > 0
                and getattr(self._local, "tx_key", None) == key
                and getattr(self._local, "tx_conn", None) is not None
            ):
                yield self._local.tx_conn
                return

            self._init_schema_for(key)
            conn = self._open_conn(key)
            started = False
            try:
                self._begin_immediate_with_retry(conn)
                started = True
                yield conn
                conn.execute("COMMIT")
            except Exception:
                if started:
                    try:
                        conn.execute("ROLLBACK")
                    except Exception:
                        pass
                raise
            finally:
                self._close_conn(conn)

    def _init_schema_for(self, key: str) -> None:
        if key in self._initialized_paths:
            return
        conn = self._open_conn(key)
        try:
            if not self._is_memory:
                conn.execute("PRAGMA journal_mode = WAL")
                conn.execute("PRAGMA synchronous = NORMAL")
            conn.executescript(
                """
                CREATE TABLE IF NOT EXISTS bots (
                    id TEXT PRIMARY KEY,
                    symbol TEXT NOT NULL,
                    status TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS pending_signals (
                    id TEXT PRIMARY KEY,
                    bot_id TEXT NOT NULL,
                    status TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS orders (
                    id TEXT PRIMARY KEY,
                    broker_order_id TEXT,
                    bot_id TEXT,
                    comp_id TEXT,
                    symbol TEXT NOT NULL,
                    status TEXT NOT NULL,
                    notional_usd REAL NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS order_fills (
                    id TEXT PRIMARY KEY,
                    order_id TEXT NOT NULL,
                    broker_order_id TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    action TEXT NOT NULL,
                    delta_qty INTEGER NOT NULL,
                    cum_filled_qty INTEGER NOT NULL,
                    fill_price REAL NOT NULL,
                    notional_usd REAL NOT NULL,
                    fee_usd REAL NOT NULL,
                    created_at TEXT NOT NULL,
                    UNIQUE(order_id, cum_filled_qty)
                );

                CREATE TABLE IF NOT EXISTS cashflow_ledger (
                    id TEXT PRIMARY KEY,
                    bot_id TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS kv_store (
                    key TEXT PRIMARY KEY,
                    value TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS manual_positions (
                    symbol TEXT PRIMARY KEY,
                    data TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS custom_etfs (
                    id TEXT PRIMARY KEY,
                    ticker TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL,
                    updated_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS manual_realized_pnl (
                    id TEXT PRIMARY KEY,
                    order_id TEXT NOT NULL,
                    symbol TEXT NOT NULL,
                    realized_pnl_usd REAL NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS compensation_queue (
                    id TEXT PRIMARY KEY,
                    symbol TEXT NOT NULL,
                    status TEXT NOT NULL,
                    data TEXT NOT NULL,
                    created_at TEXT NOT NULL
                );

                CREATE TABLE IF NOT EXISTS stock_splits (
                    symbol TEXT NOT NULL,
                    split_date TEXT NOT NULL,
                    ratio REAL NOT NULL,
                    updated_at TEXT NOT NULL,
                    PRIMARY KEY (symbol, split_date)
                );

                CREATE TABLE IF NOT EXISTS stock_split_sync (
                    symbol TEXT PRIMARY KEY,
                    synced_et_date TEXT NOT NULL,
                    synced_at_utc TEXT NOT NULL
                );
                """
            )
            conn.execute("BEGIN IMMEDIATE")
            try:
                # Schema migrations for pre-existing DBs
                cols = {r["name"] for r in conn.execute("PRAGMA table_info(orders)").fetchall()}
                if "broker_order_id" not in cols:
                    conn.execute("ALTER TABLE orders ADD COLUMN broker_order_id TEXT")
                if "comp_id" not in cols:
                    conn.execute("ALTER TABLE orders ADD COLUMN comp_id TEXT")
                conn.execute(
                    "CREATE INDEX IF NOT EXISTS idx_orders_broker_id ON orders(broker_order_id)"
                )
                conn.execute(
                    "CREATE INDEX IF NOT EXISTS idx_orders_comp_id ON orders(comp_id)"
                )
                conn.execute(
                    "CREATE INDEX IF NOT EXISTS idx_order_fills_month ON order_fills(created_at)"
                )
                conn.execute(
                    "CREATE INDEX IF NOT EXISTS idx_order_fills_order ON order_fills(order_id)"
                )
                missing_rows = conn.execute(
                    "SELECT id, data FROM orders WHERE broker_order_id IS NULL OR broker_order_id = ''"
                ).fetchall()
                for r in missing_rows:
                    try:
                        d = json.loads(r["data"])
                        bid = str(d.get("broker_order_id") or "")
                        if bid:
                            conn.execute(
                                "UPDATE orders SET broker_order_id = ? WHERE id = ?",
                                (bid, r["id"]),
                            )
                    except Exception:
                        continue
                # R3-P2-2: One-time idempotent migration persisting `base_prices_date` on legacy Custom ETFs
                # BEFORE any subsequent fill or rename can overwrite `updated_at`!
                etf_rows_mig = conn.execute(
                    "SELECT id, data, created_at, updated_at FROM custom_etfs"
                ).fetchall()
                for r in etf_rows_mig:
                    try:
                        d = json.loads(r["data"])
                        if not isinstance(d, dict):
                            continue
                        bp = d.get("base_prices") or {}
                        bpd = str(d.get("base_prices_date") or "").strip()
                        if bp and not bpd:
                            src_ts = (
                                str(d.get("updated_at") or "").strip()
                                or str(r["updated_at"] or "").strip()
                                or str(d.get("created_at") or "").strip()
                                or str(r["created_at"] or "").strip()
                            )
                            inferred_d = effective_market_date_from_iso(
                                src_ts, market=account_market(self._active_mode)
                            )
                            if inferred_d:
                                d["base_prices_date"] = inferred_d
                                if not d.get("base_prices_dates"):
                                    d["base_prices_dates"] = {
                                        str(k).upper().strip(): inferred_d for k in bp.keys()
                                    }
                                d["base_prices_date_inferred"] = True
                                validated = CustomETF.model_validate(d)
                                conn.execute(
                                    "UPDATE custom_etfs SET data = ? WHERE id = ?",
                                    (validated.model_dump_json(), r["id"]),
                                )
                    except Exception:
                        continue
                conn.execute("COMMIT")
            except Exception:
                if conn.in_transaction:
                    conn.execute("ROLLBACK")
                raise
            self._initialized_paths.add(key)
        finally:
            self._close_conn(conn)

    # ---------- Generic KV helpers (active trading DB) ----------

    def get_kv(self, key: str) -> Optional[str]:
        with self._tx() as conn:
            row = conn.execute("SELECT value FROM kv_store WHERE key = ?", (key,)).fetchone()
            return str(row["value"]) if row else None

    def set_kv(self, key: str, value: str) -> None:
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES (?, ?, ?)
                ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                """,
                (key, value, utc_now_iso()),
            )

    def get_config_kv(self, key: str) -> Optional[str]:
        """Global config DB key-value lookup (persists across broker mode switches)."""
        with self._config_tx() as conn:
            row = conn.execute("SELECT value FROM kv_store WHERE key = ?", (key,)).fetchone()
            return str(row["value"]) if row else None

    def set_config_kv(self, key: str, value: str) -> None:
        """Global config DB key-value write (persists across broker mode switches)."""
        with self._config_tx() as conn:
            conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES (?, ?, ?)
                ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                """,
                (key, value, utc_now_iso()),
            )

    # ---------- Global + Per-Account Settings (with Scoped SecretsStore scrubbing!) ----------

    def _legacy_secrets_owner_mode(self) -> Optional[str]:
        raw = (self.get_config_kv("legacy_secrets_owner_mode") or "").strip()
        return raw if raw in ACCOUNT_IDS else None

    def get_settings(self) -> AppSettings:
        now = utc_now_iso()
        legacy_owner: Optional[str] = None
        with self._config_tx() as conn:
            owner_row = conn.execute(
                "SELECT value FROM kv_store WHERE key = 'legacy_secrets_owner_mode'"
            ).fetchone()
            if owner_row and str(owner_row["value"]) in ACCOUNT_IDS:
                legacy_owner = str(owner_row["value"])

            row = conn.execute(
                "SELECT value FROM kv_store WHERE key = 'settings'"
            ).fetchone()
            if not row:
                default = AppSettings()
                scrubbed_global = {
                    f: ("" if f in SECRET_FIELDS else getattr(default, f))
                    for f in GLOBAL_SETTING_FIELDS
                }
                scrubbed_global["broker_type"] = "paper"
                conn.execute(
                    """
                    INSERT INTO kv_store(key, value, updated_at)
                    VALUES ('settings', ?, ?)
                    ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                    """,
                    (json.dumps(scrubbed_global, ensure_ascii=False), now),
                )
                global_raw: dict = scrubbed_global
            else:
                try:
                    global_raw = json.loads(row["value"])
                    if not isinstance(global_raw, dict):
                        global_raw = {}
                except Exception:
                    global_raw = {}

            # Legacy plaintext migration in global config DB: move any plaintext secret into SecretsStore & scrub SQLite!
            legacy_secrets = {
                f: str(global_raw.get(f) or "") for f in SECRET_FIELDS
            }
            if any(legacy_secrets.values()):
                mig_scope = legacy_owner or self._active_mode
                existing_store = self.secrets_store.load_all(
                    scope=mig_scope, legacy_fallback_mode=legacy_owner
                )
                merged_sec = {
                    f: legacy_secrets[f] or existing_store.get(f, "")
                    for f in SECRET_FIELDS
                }
                self.secrets_store.save_all(merged_sec, scope=mig_scope)
                for f in SECRET_FIELDS:
                    global_raw[f] = ""
                conn.execute(
                    """
                    INSERT INTO kv_store(key, value, updated_at)
                    VALUES ('settings', ?, ?)
                    ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                    """,
                    (json.dumps(global_raw, ensure_ascii=False), now),
                )

        # Load per-account isolated settings from THIS account's trading DB
        acct_raw: dict = {}
        with self._tx() as a_conn:
            a_row = a_conn.execute(
                "SELECT value FROM kv_store WHERE key = 'account_settings'"
            ).fetchone()
            if a_row:
                try:
                    parsed_a = json.loads(a_row["value"])
                    if isinstance(parsed_a, dict):
                        acct_raw = parsed_a
                except Exception:
                    acct_raw = {}
            # Defensive scrub if any secret ever appeared inside per-account SQLite
            acct_legacy_sec = {f: str(acct_raw.get(f) or "") for f in SECRET_FIELDS}
            if any(acct_legacy_sec.values()):
                existing_a = self.secrets_store.load_all(
                    scope=self._active_mode, legacy_fallback_mode=legacy_owner
                )
                merged_a = {
                    f: acct_legacy_sec[f] or existing_a.get(f, "")
                    for f in SECRET_FIELDS
                }
                self.secrets_store.save_all(merged_a, scope=self._active_mode)
                for f in SECRET_FIELDS:
                    acct_raw.pop(f, None)
                a_conn.execute(
                    """
                    INSERT INTO kv_store(key, value, updated_at)
                    VALUES ('account_settings', ?, ?)
                    ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                    """,
                    (json.dumps(acct_raw, ensure_ascii=False), now),
                )

        merged = AppSettings().model_dump()
        for f in GLOBAL_SETTING_FIELDS:
            if f not in SECRET_FIELDS and f in global_raw:
                merged[f] = global_raw[f]
        for f in ACCOUNT_SETTING_FIELDS:
            if f not in SECRET_FIELDS and f in acct_raw:
                merged[f] = acct_raw[f]

        if self._fixed_mode is not None:
            effective_mode: BrokerType = self._fixed_mode
        else:
            bt_raw = str(global_raw.get("broker_type") or self._active_mode).strip()
            effective_mode = bt_raw if bt_raw in ACCOUNT_IDS else self._active_mode  # type: ignore[assignment]

        merged["broker_type"] = effective_mode
        merged["shioaji_simulation"] = effective_mode in SHIOAJI_SIM_ACCOUNT_IDS

        loaded_secrets = self.secrets_store.load_all(
            scope=self._active_mode,
            legacy_fallback_mode=legacy_owner,
        )
        merged.update(loaded_secrets)
        return AppSettings.model_validate(merged)

    def get_kill_switch_flag(self) -> bool:
        """P1-3 / P2-2 / P2-4: Lightweight direct read of ONLY this account's persisted `kill_switch` flag.
        Immune to corrupt bot/order rows or invalid unrelated settings fields!
        """
        with self._tx() as a_conn:
            row = a_conn.execute(
                "SELECT value FROM kv_store WHERE key = 'account_settings'"
            ).fetchone()
            if row:
                try:
                    parsed = json.loads(row["value"])
                    if isinstance(parsed, dict) and "kill_switch" in parsed:
                        return bool(parsed["kill_switch"])
                except Exception:
                    pass
        return False

    def set_kill_switch_only(self, enabled: bool) -> bool:
        """P1-1 / P1-3: Atomically toggle ONLY this account's `kill_switch` inside its own DB `BEGIN IMMEDIATE`.
        NEVER touches global `config_db_path` (cannot clobber concurrent PIN/Telegram updates) and
        NEVER requires another account's engine lock!
        """
        now = utc_now_iso()
        flag = bool(enabled)
        with self._tx() as a_conn:
            row = a_conn.execute(
                "SELECT value FROM kv_store WHERE key = 'account_settings'"
            ).fetchone()
            acct_payload: dict = {}
            if row:
                try:
                    parsed = json.loads(row["value"])
                    if isinstance(parsed, dict):
                        acct_payload = parsed
                except Exception:
                    acct_payload = {}
            acct_payload["kill_switch"] = flag
            acct_payload["broker_type"] = self._active_mode
            acct_payload["shioaji_simulation"] = self._active_mode in SHIOAJI_SIM_ACCOUNT_IDS
            a_conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES ('account_settings', ?, ?)
                ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                """,
                (json.dumps(acct_payload, ensure_ascii=False), now),
            )
        return flag

    def save_settings(
        self,
        settings: AppSettings,
        sync_active_mode: bool = False,
        fields_to_update: Optional[set[str]] = None,
    ) -> AppSettings:
        """Persist split global + per-account settings with `BEGIN IMMEDIATE` field-level read-merge-write!
        - P1-3: When `fields_to_update` is provided, ONLY updates those exact fields (NEVER clobbering concurrent
          global PIN/Telegram rotations or unrelated fields on other accounts!).
        - P2-1: Passes `legacy_fallback_mode` into `SecretsStore.save_changed` so clearing a legacy key persists `""`.
        - Fixed-mode DBs (`fixed_mode != None`) NEVER mutate global `active_account_id` / `broker_type`.
        """
        now = utc_now_iso()
        target_mode: BrokerType = (
            self._fixed_mode if self._fixed_mode is not None else settings.broker_type
        )
        legacy_owner = self._legacy_secrets_owner_mode()

        # 0) Persist changed secrets (strictly scoped to `fields_to_update` when supplied!)
        secret_fields_scope = (
            tuple(f for f in SECRET_FIELDS if f in fields_to_update)
            if fields_to_update is not None
            else SECRET_FIELDS
        )
        if secret_fields_scope:
            if target_mode == self._active_mode:
                secret_vals = {f: (getattr(settings, f, "") or "") for f in secret_fields_scope}
                self.secrets_store.save_changed(
                    secret_vals,
                    scope=self._active_mode,
                    legacy_fallback_mode=legacy_owner,
                )
            else:
                cur_mode_sec = self.secrets_store.load_all(
                    scope=self._active_mode, legacy_fallback_mode=legacy_owner
                )
                tgt_existing = self.secrets_store.load_all(
                    scope=target_mode, legacy_fallback_mode=legacy_owner
                )
                merged_sec: dict[str, str] = {}
                for f in secret_fields_scope:
                    if f in GLOBAL_SECRET_FIELDS:
                        merged_sec[f] = getattr(settings, f, "") or ""
                    else:
                        cand = getattr(settings, f, "") or ""
                        if cand != (cur_mode_sec.get(f) or ""):
                            merged_sec[f] = cand
                        else:
                            merged_sec[f] = tgt_existing.get(f, "")
                self.secrets_store.save_changed(
                    merged_sec,
                    scope=target_mode,
                    legacy_fallback_mode=legacy_owner,
                )

            # Clear legacy credential assignment reminder once user explicitly sets Shioaji creds on Sim/Live
            if target_mode in SHIOAJI_ACCOUNT_IDS and any(
                f in BROKER_SECRET_FIELDS and bool((getattr(settings, f, "") or "").strip())
                for f in secret_fields_scope
            ):
                if self.get_config_kv("legacy_credentials_need_assignment") == "1":
                    self.set_config_kv("legacy_credentials_need_assignment", "0")

        # 1) Persist GLOBAL fields into config DB using atomic read-merge-write (SKIP completely if no global field changed!)
        global_fields_to_write = (
            [f for f in GLOBAL_SETTING_FIELDS if f not in SECRET_FIELDS and f in fields_to_update]
            if fields_to_update is not None
            else [f for f in GLOBAL_SETTING_FIELDS if f not in SECRET_FIELDS]
        )
        should_write_unbound_mode = self._fixed_mode is None and (
            fields_to_update is None or "broker_type" in fields_to_update
        )
        if global_fields_to_write or should_write_unbound_mode:
            with self._config_tx() as cfg_conn:
                existing_cfg_row = cfg_conn.execute(
                    "SELECT value FROM kv_store WHERE key = 'settings'"
                ).fetchone()
                existing_cfg: dict = {}
                if existing_cfg_row:
                    try:
                        parsed = json.loads(existing_cfg_row["value"])
                        if isinstance(parsed, dict):
                            existing_cfg = parsed
                    except Exception:
                        existing_cfg = {}

                global_payload = dict(existing_cfg)
                for f in SECRET_FIELDS:
                    global_payload[f] = ""
                for f in global_fields_to_write:
                    global_payload[f] = getattr(settings, f)
                if self._fixed_mode is not None:
                    prev_bt = str(existing_cfg.get("broker_type") or "paper").strip()
                    global_payload["broker_type"] = prev_bt if prev_bt in ACCOUNT_IDS else "paper"
                elif should_write_unbound_mode:
                    global_payload["broker_type"] = target_mode
                    cfg_conn.execute(
                        """
                        INSERT INTO kv_store(key, value, updated_at)
                        VALUES ('active_account_id', ?, ?)
                        ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                        """,
                        (target_mode, now),
                    )
                cfg_conn.execute(
                    """
                    INSERT INTO kv_store(key, value, updated_at)
                    VALUES ('settings', ?, ?)
                    ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                    """,
                    (json.dumps(global_payload, ensure_ascii=False), now),
                )

        # 2) Persist PER-ACCOUNT fields into THIS account's isolated DB using atomic read-merge-write!
        if target_mode == self._active_mode:
            acct_fields_to_write = (
                [f for f in ACCOUNT_SETTING_FIELDS if f not in SECRET_FIELDS and f in fields_to_update]
                if fields_to_update is not None
                else [f for f in ACCOUNT_SETTING_FIELDS if f not in SECRET_FIELDS]
            )
            if acct_fields_to_write:
                with self._tx() as a_conn:
                    existing_a_row = a_conn.execute(
                        "SELECT value FROM kv_store WHERE key = 'account_settings'"
                    ).fetchone()
                    acct_payload: dict = {}
                    if existing_a_row:
                        try:
                            parsed_a = json.loads(existing_a_row["value"])
                            if isinstance(parsed_a, dict):
                                acct_payload = parsed_a
                        except Exception:
                            acct_payload = {}
                    for f in SECRET_FIELDS:
                        acct_payload.pop(f, None)
                    for f in acct_fields_to_write:
                        acct_payload[f] = getattr(settings, f)
                    acct_payload["broker_type"] = self._active_mode
                    acct_payload["shioaji_simulation"] = self._active_mode in SHIOAJI_SIM_ACCOUNT_IDS
                    a_conn.execute(
                        """
                        INSERT INTO kv_store(key, value, updated_at)
                        VALUES ('account_settings', ?, ?)
                        ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                        """,
                        (json.dumps(acct_payload, ensure_ascii=False), now),
                    )

        if self._fixed_mode is None and sync_active_mode and target_mode != self._active_mode:
            self.set_active_mode(target_mode)
        return settings

    # ---------- Per-Mode Pools (with optimistic locking version) ----------

    def get_pools(self) -> PoolAllocation:
        with self._tx() as conn:
            return self._load_or_init_pools(conn)

    def _load_or_init_pools(self, conn: sqlite3.Connection) -> PoolAllocation:
        """Read the pools row inside the caller's transaction, creating the per-account default when missing
        and funding Shioaji simulation ledgers created before simulation accounts had starting cash.
        """
        row = conn.execute("SELECT value FROM kv_store WHERE key = 'pools'").fetchone()
        if not row:
            pools = default_pools_for_account(self._active_mode)
        else:
            pools = PoolAllocation.model_validate_json(row["value"])
            if not self._is_unfunded_blank_shioaji_sim(conn, pools):
                return pools
            seed = default_pools_for_account(self._active_mode)
            # Keep the user's target percentages; bump `version` so a stale open editor gets a 409.
            pools = pools.model_copy(
                update={
                    "version": max(int(pools.version or 1), 1) + 1,
                    "total_capital_usd": seed.total_capital_usd,
                    "emergency_cash_usd": seed.emergency_cash_usd,
                    "broker_cash_usd": seed.broker_cash_usd,
                    "balance_confirmed": True,
                }
            )
            logger.info("Funded blank simulation account %s with default simulated cash", self._active_mode)
        conn.execute(
            """
            INSERT INTO kv_store(key, value, updated_at)
            VALUES ('pools', ?, ?)
            ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
            """,
            (pools.model_dump_json(), utc_now_iso()),
        )
        return pools

    def _is_unfunded_blank_shioaji_sim(self, conn: sqlite3.Connection, pools: PoolAllocation) -> bool:
        """True only for a Shioaji SIMULATION ledger that still holds its untouched zero-cash placeholder and
        has never traded. Any user cash edit sets `balance_confirmed=True` (including an edit to 0), and any
        row in any trading table (even a corrupt one) disqualifies the account.
        """
        if self._active_mode not in SHIOAJI_SIM_ACCOUNT_IDS or pools.balance_confirmed is True:
            return False
        if any(
            abs(float(v or 0.0)) > 0.01
            for v in (pools.broker_cash_usd, pools.sgov_parked_usd, pools.skimmed_cash_pool_usd)
        ):
            return False
        emergency = float(pools.emergency_cash_usd or 0.0)
        if abs(emergency) > 0.01 and abs(emergency - LEGACY_EMERGENCY_PLACEHOLDER_USD) > 0.01:
            return False
        return not any(
            conn.execute(f"SELECT 1 FROM {tbl} LIMIT 1").fetchone()
            for tbl in (*_TRADING_TABLES, "custom_etfs")
        )

    def save_pools(
        self,
        pools: PoolAllocation,
        expected_version: Optional[int] = None,
        confirm_balance: Optional[bool] = None,
    ) -> PoolAllocation:
        """Save pools with optimistic locking.
        R2 P3-5: NEVER silently confirm `balance_confirmed=True` on automated fills, broker cash sync,
        or non-cash edits! Only an explicit `confirm_balance=True` (or user cash-field edit) sets it True;
        a legacy untouched `$23,127` row mutated without confirmation latches `balance_confirmed=False`
        before bumping `version` so the warning cannot be lost!
        """
        with self._tx() as conn:
            row = conn.execute(
                "SELECT value FROM kv_store WHERE key = 'pools'"
            ).fetchone()
            cur_pools = PoolAllocation.model_validate_json(row["value"]) if row else None
            if expected_version is not None:
                cur_ver = cur_pools.version if cur_pools is not None else 1
                if cur_ver != expected_version:
                    raise ValueError(
                        f"資金池已被成交或同步更新（版本 {cur_ver} != {expected_version}），請重新整理後再修改"
                    )
            if confirm_balance is True:
                pools.balance_confirmed = True
            elif confirm_balance is False:
                pools.balance_confirmed = False
            elif self._active_mode not in SIMULATION_ACCOUNT_IDS and pools.balance_confirmed is None:
                ref_pools = cur_pools if cur_pools is not None else pools
                if is_pools_unconfirmed(ref_pools, is_simulation=False):
                    pools.balance_confirmed = False
            pools.version = max(int(pools.version or 1), 1) + 1
            conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES ('pools', ?, ?)
                ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                """,
                (pools.model_dump_json(), utc_now_iso()),
            )
        return pools

    # ---------- Paper Sandbox Reset ----------

    def reset_active_ledger(self) -> None:
        """Clear all bots, orders, signals, positions, compensations, and ledger in the active mode DB."""
        with self._tx() as conn:
            conn.execute("DELETE FROM bots")
            conn.execute("DELETE FROM pending_signals")
            conn.execute("DELETE FROM orders")
            conn.execute("DELETE FROM order_fills")
            conn.execute("DELETE FROM cashflow_ledger")
            conn.execute("DELETE FROM manual_positions")
            conn.execute("DELETE FROM manual_realized_pnl")
            conn.execute("DELETE FROM custom_etfs")
            conn.execute("DELETE FROM compensation_queue")
            conn.execute(
                "DELETE FROM kv_store WHERE key IN ('pools', 'velocity_guard_state', 'archived_custom_etf_realized_pnl_usd')"
            )
            # P2-1: Mark demo_seeded_once so restarting after a Paper reset NEVER re-seeds demo bots!
            conn.execute(
                """
                INSERT INTO kv_store(key, value, updated_at)
                VALUES ('demo_seeded_once', '1', ?)
                ON CONFLICT(key) DO UPDATE SET value = '1', updated_at = excluded.updated_at
                """,
                (utc_now_iso(),),
            )

    # ---------- Bots ----------

    def list_bots(self) -> list[BotConfig]:
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM bots ORDER BY created_at DESC"
            ).fetchall()
            return [BotConfig.model_validate_json(r["data"]) for r in rows]

    def list_bots_safe(self) -> tuple[list[BotConfig], list[dict[str, str]]]:
        """P2-4: Load all valid bots while reporting corrupt rows WITHOUT overwriting or deleting them
        (a corrupt bot row may still represent real shares at the broker!).
        """
        valid: list[BotConfig] = []
        corrupt: list[dict[str, str]] = []
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT id, symbol, status, data FROM bots ORDER BY created_at DESC"
            ).fetchall()
            for r in rows:
                try:
                    valid.append(BotConfig.model_validate_json(r["data"]))
                except Exception as exc:
                    logger.exception(
                        "Skipping corrupt bot row id=%s symbol=%s in %s (left intact on disk)",
                        r["id"],
                        r["symbol"],
                        self._active_mode,
                    )
                    corrupt.append(
                        {
                            "bot_id": str(r["id"] or ""),
                            "symbol": str(r["symbol"] or ""),
                            "status": str(r["status"] or ""),
                            "error": str(exc),
                        }
                    )
        return valid, corrupt

    def get_idempotency_result(self, key: str) -> Optional[dict]:
        clean = (key or "").strip()
        if not clean:
            return None
        raw = self.get_kv(f"idem:{clean}")
        if not raw:
            return None
        try:
            parsed = json.loads(raw)
            return parsed if isinstance(parsed, dict) else None
        except Exception:
            return None

    def save_idempotency_result(self, key: str, payload: dict) -> None:
        clean = (key or "").strip()
        if not clean:
            return
        self.set_kv(f"idem:{clean}", json.dumps(payload, ensure_ascii=False))

    def find_order_by_idempotency_key(self, key: str) -> Optional[OrderRecord]:
        clean = (key or "").strip()
        if not clean:
            return None
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM orders WHERE json_extract(data, '$.idempotency_key') = ? ORDER BY created_at DESC LIMIT 1",
                (clean,),
            ).fetchone()
            if row:
                try:
                    return OrderRecord.model_validate_json(row["data"])
                except Exception:
                    return None
        return None

    def find_orders_by_idempotency_prefix(self, prefix: str) -> list[OrderRecord]:
        """Find ALL orders whose `idempotency_key` starts with `prefix` (used for multi-leg Custom ETF replay!)."""
        clean = (prefix or "").strip()
        if not clean:
            return []
        escaped = clean.replace("\\", "\\\\").replace("%", "\\%").replace("_", "\\_") + "%"
        out: list[OrderRecord] = []
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM orders WHERE json_extract(data, '$.idempotency_key') LIKE ? ESCAPE '\\' ORDER BY created_at ASC",
                (escaped,),
            ).fetchall()
            for r in rows:
                try:
                    ord_rec = OrderRecord.model_validate_json(r["data"])
                    if (ord_rec.idempotency_key or "").startswith(clean):
                        out.append(ord_rec)
                except Exception:
                    continue
        return out

    def get_bot(self, bot_id: str) -> Optional[BotConfig]:
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM bots WHERE id = ?", (bot_id,)
            ).fetchone()
            return BotConfig.model_validate_json(row["data"]) if row else None

    def save_bot(self, bot: BotConfig) -> BotConfig:
        now = utc_now_iso()
        if not bot.created_at:
            bot.created_at = now
        bot.updated_at = now
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO bots(id, symbol, status, data, created_at, updated_at)
                VALUES (?, ?, ?, ?, ?, ?)
                ON CONFLICT(id) DO UPDATE SET
                    symbol = excluded.symbol,
                    status = excluded.status,
                    data = excluded.data,
                    updated_at = excluded.updated_at
                """,
                (
                    bot.id,
                    bot.symbol,
                    bot.status,
                    bot.model_dump_json(),
                    bot.created_at,
                    bot.updated_at,
                ),
            )
        return bot

    def delete_bot(self, bot_id: str) -> bool:
        with self._tx() as conn:
            cur = conn.execute("DELETE FROM bots WHERE id = ?", (bot_id,))
            return cur.rowcount > 0

    # ---------- Legacy Pending Signals (read-only archive; semi-auto approval removed in Phase 13) ----------

    def expire_legacy_pending_signals(self) -> int:
        """Expire every leftover 'pending' row. Works on raw JSON so one unreadable row cannot block the rest."""
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT id, data FROM pending_signals WHERE status = 'pending'"
            ).fetchall()
            now = utc_now_iso()
            for r in rows:
                data = r["data"]
                try:
                    data = json.dumps(
                        {**json.loads(data), "status": "expired", "resolved_at": now}, ensure_ascii=False
                    )
                except (TypeError, ValueError):
                    logger.warning("Expiring unreadable legacy signal row %s as-is", r["id"])
                conn.execute(
                    "UPDATE pending_signals SET status = 'expired', data = ? WHERE id = ?", (data, r["id"])
                )
            return len(rows)

    def list_signals(self, status: Optional[str] = None) -> list[PendingSignal]:
        with self._tx() as conn:
            if status:
                rows = conn.execute(
                    "SELECT data FROM pending_signals WHERE status = ? ORDER BY created_at DESC",
                    (status,),
                ).fetchall()
            else:
                rows = conn.execute(
                    "SELECT data FROM pending_signals ORDER BY created_at DESC LIMIT 100"
                ).fetchall()
            return [PendingSignal.model_validate_json(r["data"]) for r in rows]

    def get_signal(self, signal_id: str) -> Optional[PendingSignal]:
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM pending_signals WHERE id = ?", (signal_id,)
            ).fetchone()
            return PendingSignal.model_validate_json(row["data"]) if row else None

    def save_signal(self, signal: PendingSignal) -> PendingSignal:
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO pending_signals(id, bot_id, status, data, created_at)
                VALUES (?, ?, ?, ?, ?)
                ON CONFLICT(id) DO UPDATE SET
                    status = excluded.status,
                    data = excluded.data
                """,
                (
                    signal.id,
                    signal.bot_id,
                    signal.status,
                    signal.model_dump_json(),
                    signal.created_at,
                ),
            )
        return signal

    # ---------- Orders & Order Fills ----------

    def list_orders(self, limit: int = 200) -> list[OrderRecord]:
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM orders ORDER BY created_at DESC LIMIT ?", (limit,)
            ).fetchall()
            return [OrderRecord.model_validate_json(r["data"]) for r in rows]

    def list_open_orders(self) -> list[OrderRecord]:
        placeholders = ",".join("?" for _ in OPEN_ORDER_STATUSES)
        with self._tx() as conn:
            rows = conn.execute(
                f"SELECT data FROM orders WHERE status IN ({placeholders}) ORDER BY created_at ASC",
                OPEN_ORDER_STATUSES,
            ).fetchall()
            return [OrderRecord.model_validate_json(r["data"]) for r in rows]

    def list_reserved_orders(self) -> list[OrderRecord]:
        """P0-5: All open orders PLUS `needs_review` orders whose funds/shares remain locked until resolved."""
        placeholders = ",".join("?" for _ in RESERVED_ORDER_STATUSES)
        with self._tx() as conn:
            rows = conn.execute(
                f"SELECT data FROM orders WHERE status IN ({placeholders}) ORDER BY created_at ASC",
                RESERVED_ORDER_STATUSES,
            ).fetchall()
            return [OrderRecord.model_validate_json(r["data"]) for r in rows]

    def list_orders_needing_sync(self) -> list[OrderRecord]:
        """P2-7: SQL-level filtering (NO LIMIT 250 truncation!) so older `needs_review` and
        tentative-price orders NEVER drop off sync, plus recent 5-day cancelled/rejected late-fill recovery.
        """
        cutoff_iso = (datetime.now(timezone.utc) - timedelta(days=5)).isoformat()
        placeholders = ",".join("?" for _ in RESERVED_ORDER_STATUSES)
        with self._tx() as conn:
            rows = conn.execute(
                f"""
                SELECT data FROM orders
                WHERE status IN ({placeholders})
                   OR json_extract(data, '$.tentative_fill_price') IN (1, 'true')
                   OR (
                       status IN ('cancelled', 'rejected', 'expired')
                       AND broker_order_id != ''
                       AND COALESCE(json_extract(data, '$.updated_at'), created_at) >= ?
                   )
                ORDER BY created_at ASC
                """,
                (*RESERVED_ORDER_STATUSES, cutoff_iso),
            ).fetchall()
            return [OrderRecord.model_validate_json(r["data"]) for r in rows]

    def list_needs_review_orders(self, bot_id: Optional[str] = None) -> list[OrderRecord]:
        with self._tx() as conn:
            if bot_id:
                rows = conn.execute(
                    "SELECT data FROM orders WHERE status = 'needs_review' AND bot_id = ? ORDER BY created_at ASC",
                    (bot_id,),
                ).fetchall()
            else:
                rows = conn.execute(
                    "SELECT data FROM orders WHERE status = 'needs_review' ORDER BY created_at ASC"
                ).fetchall()
            return [OrderRecord.model_validate_json(r["data"]) for r in rows]

    def get_order_by_id(self, order_id: str) -> Optional[OrderRecord]:
        if not order_id:
            return None
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM orders WHERE id = ? LIMIT 1", (order_id,)
            ).fetchone()
            return OrderRecord.model_validate_json(row["data"]) if row else None

    def get_order_by_broker_id(self, broker_order_id: str) -> Optional[OrderRecord]:
        if not broker_order_id:
            return None
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM orders WHERE broker_order_id = ? LIMIT 1",
                (broker_order_id,),
            ).fetchone()
            return OrderRecord.model_validate_json(row["data"]) if row else None

    def find_order_by_comp_id(self, comp_id: str) -> Optional[OrderRecord]:
        if not comp_id:
            return None
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM orders WHERE comp_id = ? ORDER BY created_at DESC LIMIT 1",
                (comp_id,),
            ).fetchone()
            return OrderRecord.model_validate_json(row["data"]) if row else None

    def find_orders_by_comp_id(self, comp_id: str) -> list[OrderRecord]:
        if not comp_id:
            return []
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM orders WHERE comp_id = ? ORDER BY created_at ASC",
                (comp_id,),
            ).fetchall()
            return [OrderRecord.model_validate_json(r["data"]) for r in rows]

    def list_orders_by_etf_basket(self, basket_id: str) -> list[OrderRecord]:
        """Every child order one Custom ETF bot basket ever produced (any status)."""
        if not basket_id:
            return []
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM orders WHERE json_extract(data, '$.etf_basket_id') = ? ORDER BY created_at ASC",
                (basket_id,),
            ).fetchall()
            return [OrderRecord.model_validate_json(r["data"]) for r in rows]

    def save_order(self, order: OrderRecord) -> OrderRecord:
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO orders(id, broker_order_id, bot_id, comp_id, symbol, status, notional_usd, data, created_at)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)
                ON CONFLICT(id) DO UPDATE SET
                    broker_order_id = excluded.broker_order_id,
                    comp_id = excluded.comp_id,
                    status = excluded.status,
                    notional_usd = excluded.notional_usd,
                    data = excluded.data
                """,
                (
                    order.id,
                    order.broker_order_id,
                    order.bot_id,
                    order.comp_id,
                    order.symbol,
                    order.status,
                    order.notional_usd,
                    order.model_dump_json(),
                    order.created_at,
                ),
            )
        return order

    def delete_order(self, order_id: str) -> bool:
        """P1-3: Delete an UNSENT `pending_submit` order rolled back before `broker.place_order` was called."""
        with self._tx() as conn:
            cur = conn.execute(
                "DELETE FROM orders WHERE id = ? AND status = 'pending_submit'",
                (order_id,),
            )
            return cur.rowcount > 0

    def record_order_fill(
        self,
        order_id: str,
        broker_order_id: str,
        symbol: str,
        action: str,
        delta_qty: int,
        cum_filled_qty: int,
        fill_price: float,
        notional_usd: float,
        fee_usd: float,
        created_at: Optional[str] = None,
    ) -> bool:
        """Insert a deduplicated fill chunk. Returns False if (order_id, cum_filled_qty) was already settled."""
        ts = created_at or utc_now_iso()
        with self._tx() as conn:
            cur = conn.execute(
                """
                INSERT OR IGNORE INTO order_fills(
                    id, order_id, broker_order_id, symbol, action,
                    delta_qty, cum_filled_qty, fill_price, notional_usd, fee_usd, created_at
                )
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (
                    f"fill-{uuid.uuid4().hex[:10]}",
                    order_id,
                    broker_order_id,
                    symbol,
                    action,
                    int(delta_qty),
                    int(cum_filled_qty),
                    round(float(fill_price), 4),
                    round(float(notional_usd), 2),
                    round(float(fee_usd), 2),
                    ts,
                ),
            )
            return cur.rowcount == 1

    def list_fills_since(self, since_iso: str, action: Optional[str] = None) -> list[dict[str, Any]]:
        """Wave 2 (A3): fill chunks booked at/after `since_iso`, joined with their order's owner
        (`bot_id`, `leg_type`, `custom_etf_id`) — the source of truth for "bought today" (T+0 lock)."""
        sql = (
            "SELECT f.order_id AS order_id, f.symbol AS symbol, f.action AS action, f.delta_qty AS qty, "
            "f.created_at AS created_at, o.bot_id AS bot_id, json_extract(o.data, '$.leg_type') AS leg_type, "
            "json_extract(o.data, '$.custom_etf_id') AS custom_etf_id, "
            "json_extract(o.data, '$.effective_et_date') AS effective_et_date, "
            "json_extract(o.data, '$.submitted_et_date') AS submitted_et_date "
            "FROM order_fills f JOIN orders o ON o.id = f.order_id WHERE f.created_at >= ?"
        )
        params: list[Any] = [since_iso]
        if action:
            sql += " AND f.action = ?"
            params.append(action)
        with self._tx() as conn:
            rows = conn.execute(sql, tuple(params)).fetchall()
        return [
            {
                "order_id": str(r["order_id"] or ""),
                "symbol": str(r["symbol"] or "").upper(),
                "action": str(r["action"] or ""),
                "qty": int(r["qty"] or 0),
                "created_at": str(r["created_at"] or ""),
                "bot_id": r["bot_id"],
                "leg_type": r["leg_type"],
                "custom_etf_id": r["custom_etf_id"],
                "session_date": str(r["effective_et_date"] or r["submitted_et_date"] or "")[:10],
            }
            for r in rows
        ]

    def delete_order_fills_above(self, order_id: str, prev_cum_qty: int) -> int:
        """P1-1 / P1-2: Remove manually entered fill chunks above `prev_cum_qty` on reversal so
        monthly traded volume is restored AND re-entry or subsequent broker fills never hit unique-key conflicts!
        """
        with self._tx() as conn:
            cur = conn.execute(
                "DELETE FROM order_fills WHERE order_id = ? AND cum_filled_qty > ?",
                (order_id, int(prev_cum_qty)),
            )
            return cur.rowcount

    def adjust_order_fills_for_price_correction(
        self,
        order_id: str,
        new_avg_price: float,
        new_total_notional: float,
        new_total_fee: float,
    ) -> None:
        """Adjust fill totals when late Shioaji deals finalize a tentative fill price."""
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT id, delta_qty FROM order_fills WHERE order_id = ? ORDER BY cum_filled_qty ASC",
                (order_id,),
            ).fetchall()
            if not rows:
                return
            total_q = sum(int(r["delta_qty"]) for r in rows)
            if total_q <= 0:
                return
            booked_n = 0.0
            booked_f = 0.0
            for idx, r in enumerate(rows):
                if idx == len(rows) - 1:
                    n_part = round(new_total_notional - booked_n, 2)
                    f_part = round(new_total_fee - booked_f, 2)
                else:
                    ratio = int(r["delta_qty"]) / total_q
                    n_part = round(new_total_notional * ratio, 2)
                    f_part = round(new_total_fee * ratio, 2)
                    booked_n += n_part
                    booked_f += f_part
                conn.execute(
                    "UPDATE order_fills SET fill_price = ?, notional_usd = ?, fee_usd = ? WHERE id = ?",
                    (round(new_avg_price, 4), n_part, f_part, r["id"]),
                )

    def get_monthly_traded_volume_usd(
        self,
        year_month: Optional[str] = None,
        exclude_order_id: Optional[str] = None,
    ) -> float:
        """Sum ACTUAL executed fill notional USD in YYYY-MM (including partial-then-cancelled orders!)."""
        ym = year_month or datetime.now(timezone.utc).strftime("%Y-%m")
        with self._tx() as conn:
            if exclude_order_id:
                row_fills = conn.execute(
                    """
                    SELECT COALESCE(SUM(notional_usd), 0.0) AS total
                    FROM order_fills
                    WHERE substr(created_at, 1, 7) = ?
                      AND order_id != ?
                    """,
                    (ym, exclude_order_id),
                ).fetchone()
                # Also include legacy orders with no rows in order_fills (e.g. seeded/pre-migration fills)
                row_legacy = conn.execute(
                    """
                    SELECT COALESCE(SUM(notional_usd), 0.0) AS total
                    FROM orders
                    WHERE status IN ('filled', 'partially_filled')
                      AND substr(created_at, 1, 7) = ?
                      AND id != ?
                      AND id NOT IN (SELECT DISTINCT order_id FROM order_fills)
                    """,
                    (ym, exclude_order_id),
                ).fetchone()
            else:
                row_fills = conn.execute(
                    """
                    SELECT COALESCE(SUM(notional_usd), 0.0) AS total
                    FROM order_fills
                    WHERE substr(created_at, 1, 7) = ?
                    """,
                    (ym,),
                ).fetchone()
                row_legacy = conn.execute(
                    """
                    SELECT COALESCE(SUM(notional_usd), 0.0) AS total
                    FROM orders
                    WHERE status IN ('filled', 'partially_filled')
                      AND substr(created_at, 1, 7) = ?
                      AND id NOT IN (SELECT DISTINCT order_id FROM order_fills)
                    """,
                    (ym,),
                ).fetchone()
            total = float(row_fills["total"] or 0.0) + float(row_legacy["total"] or 0.0)
            return round(total, 2)

    def list_recent_order_fills(self, since_iso: str) -> list[dict[str, Any]]:
        """Return raw `order_fills` rows created at/after `since_iso` for exact per-fill NYSE T+1 settlement checks."""
        with self._tx() as conn:
            rows = conn.execute(
                """
                SELECT order_id, action, notional_usd, fee_usd, created_at, delta_qty
                FROM order_fills
                WHERE created_at >= ?
                ORDER BY created_at DESC
                """,
                (since_iso,),
            ).fetchall()
            return [
                {
                    "order_id": str(r["order_id"]),
                    "action": str(r["action"] or "").upper(),
                    "notional_usd": float(r["notional_usd"] or 0.0),
                    "fee_usd": float(r["fee_usd"] or 0.0),
                    "created_at": str(r["created_at"] or ""),
                    "delta_qty": int(r["delta_qty"] or 0),
                }
                for r in rows
            ]

    # ---------- Cashflow / Skimming Ledger ----------

    def list_ledger(self, limit: int = 200) -> list[CashflowEntry]:
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM cashflow_ledger ORDER BY created_at DESC LIMIT ?",
                (limit,),
            ).fetchall()
            return [CashflowEntry.model_validate_json(r["data"]) for r in rows]

    def save_ledger_entry(self, entry: CashflowEntry) -> CashflowEntry:
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO cashflow_ledger(id, bot_id, symbol, data, created_at)
                VALUES (?, ?, ?, ?, ?)
                """,
                (
                    entry.id,
                    entry.bot_id,
                    entry.symbol,
                    entry.model_dump_json(),
                    entry.created_at,
                ),
            )
        return entry

    # ---------- Manual Spot Positions & Persistent Realized PnL ----------

    def list_manual_positions(self) -> list[ManualPosition]:
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM manual_positions ORDER BY symbol ASC"
            ).fetchall()
            return [ManualPosition.model_validate_json(r["data"]) for r in rows]

    def list_manual_positions_safe(self) -> tuple[list[ManualPosition], list[dict[str, str]]]:
        """P3-11: Load valid manual positions while reporting corrupt rows WITHOUT raising or overwriting."""
        valid: list[ManualPosition] = []
        corrupt: list[dict[str, str]] = []
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT symbol, data FROM manual_positions ORDER BY symbol ASC"
            ).fetchall()
            for r in rows:
                try:
                    valid.append(ManualPosition.model_validate_json(r["data"]))
                except Exception as exc:
                    logger.exception(
                        "Skipping corrupt manual_position row symbol=%s in %s (left intact on disk)",
                        r["symbol"],
                        self._active_mode,
                    )
                    corrupt.append({"symbol": str(r["symbol"] or ""), "error": str(exc)})
        return valid, corrupt

    def get_portfolio_valuation_snapshot(
        self,
        *,
        fail_on_corrupt_bot_or_manual: bool = False,
    ) -> tuple[
        PoolAllocation,
        list[BotConfig],
        list[dict[str, str]],
        list[ManualPosition],
        list[dict[str, str]],
        list[CustomETF],
        list[dict[str, str]],
    ]:
        """P3-10: Read pools, bots, manual_positions, and custom_etfs inside ONE single SQLite
        transaction (MVCC snapshot isolation) so concurrent fills never double-count or drop cash/shares!
        """
        with self._tx() as conn:
            pools = self._load_or_init_pools(conn)

            bots: list[BotConfig] = []
            corrupt_bots: list[dict[str, str]] = []
            for r in conn.execute("SELECT id, symbol, data FROM bots ORDER BY created_at DESC").fetchall():
                try:
                    bots.append(BotConfig.model_validate_json(r["data"]))
                except Exception as exc:
                    if fail_on_corrupt_bot_or_manual:
                        raise
                    logger.exception(
                        "Skipping corrupt bot row id=%s symbol=%s in %s",
                        r["id"],
                        r["symbol"],
                        self._active_mode,
                    )
                    corrupt_bots.append(
                        {"bot_id": str(r["id"] or ""), "symbol": str(r["symbol"] or ""), "error": str(exc)}
                    )

            manual_positions: list[ManualPosition] = []
            corrupt_manual: list[dict[str, str]] = []
            for r in conn.execute(
                "SELECT symbol, data FROM manual_positions ORDER BY symbol ASC"
            ).fetchall():
                try:
                    manual_positions.append(ManualPosition.model_validate_json(r["data"]))
                except Exception as exc:
                    if fail_on_corrupt_bot_or_manual:
                        raise
                    logger.exception(
                        "Skipping corrupt manual_position row symbol=%s in %s",
                        r["symbol"],
                        self._active_mode,
                    )
                    corrupt_manual.append({"symbol": str(r["symbol"] or ""), "error": str(exc)})

            custom_etfs: list[CustomETF] = []
            corrupt_etfs: list[dict[str, str]] = []
            for r in conn.execute(
                "SELECT id, ticker, data FROM custom_etfs ORDER BY created_at DESC"
            ).fetchall():
                try:
                    custom_etfs.append(CustomETF.model_validate_json(r["data"]))
                except Exception as exc:
                    logger.exception(
                        "Skipping corrupt custom_etf row id=%s ticker=%s in %s",
                        r["id"],
                        r["ticker"],
                        self._active_mode,
                    )
                    corrupt_etfs.append(
                        {
                            "etf_id": str(r["id"] or ""),
                            "ticker": str(r["ticker"] or ""),
                            "error": str(exc),
                        }
                    )

        return pools, bots, corrupt_bots, manual_positions, corrupt_manual, custom_etfs, corrupt_etfs

    def get_manual_position(self, symbol: str) -> Optional[ManualPosition]:
        sym = symbol.upper().strip()
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM manual_positions WHERE symbol = ?", (sym,)
            ).fetchone()
            return ManualPosition.model_validate_json(row["data"]) if row else None

    def save_manual_position(self, pos: ManualPosition) -> ManualPosition:
        pos.symbol = pos.symbol.upper().strip()
        pos.updated_at = utc_now_iso()
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO manual_positions(symbol, data, updated_at)
                VALUES (?, ?, ?)
                ON CONFLICT(symbol) DO UPDATE SET
                    data = excluded.data,
                    updated_at = excluded.updated_at
                """,
                (pos.symbol, pos.model_dump_json(), pos.updated_at),
            )
        return pos

    def delete_manual_position(self, symbol: str) -> None:
        sym = symbol.upper().strip()
        with self._tx() as conn:
            conn.execute("DELETE FROM manual_positions WHERE symbol = ?", (sym,))

    def save_manual_realized_pnl(self, entry: ManualRealizedPnLEntry) -> ManualRealizedPnLEntry:
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO manual_realized_pnl(id, order_id, symbol, realized_pnl_usd, data, created_at)
                VALUES (?, ?, ?, ?, ?, ?)
                """,
                (
                    entry.id,
                    entry.order_id,
                    entry.symbol.upper().strip(),
                    round(float(entry.realized_pnl_usd), 2),
                    entry.model_dump_json(),
                    entry.created_at,
                ),
            )
        return entry

    def get_total_manual_realized_pnl_usd(self) -> float:
        with self._tx() as conn:
            row = conn.execute(
                "SELECT COALESCE(SUM(realized_pnl_usd), 0.0) AS total FROM manual_realized_pnl"
            ).fetchone()
            return round(float(row["total"] or 0.0), 2)

    # ---------- Off-Hours Open Compensation Queue ----------

    def quarantine_corrupt_compensation_rows(self) -> list[dict[str, str]]:
        """P2-5: Quarantine any corrupt JSON rows in `compensation_queue` so startup recovery and
        monitoring NEVER stall forever on a single bad row!
        Preserves raw corrupt data in `kv_store` under `quarantined_comp:<id>` and rewrites the row
        as a valid `status='failed'` record so the operator sees it clearly in UI & logs.
        """
        quarantined: list[dict[str, str]] = []
        now = utc_now_iso()
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT id, symbol, status, data, created_at FROM compensation_queue"
            ).fetchall()
            for r in rows:
                try:
                    QueuedCompensationOrder.model_validate_json(r["data"])
                except Exception as exc:
                    row_id = str(r["id"] or f"corrupt-{uuid.uuid4().hex[:6]}")
                    sym = str(r["symbol"] or "UNKNOWN").upper()[:12] or "UNKNOWN"
                    old_status = str(r["status"] or "unknown")
                    raw_data = str(r["data"] or "")
                    created = str(r["created_at"] or now)
                    # Backup forensic payload in kv_store
                    conn.execute(
                        """
                        INSERT INTO kv_store(key, value, updated_at)
                        VALUES (?, ?, ?)
                        ON CONFLICT(key) DO UPDATE SET value = excluded.value, updated_at = excluded.updated_at
                        """,
                        (
                            f"quarantined_comp:{row_id}",
                            json.dumps(
                                {
                                    "id": row_id,
                                    "symbol": sym,
                                    "old_status": old_status,
                                    "error": str(exc),
                                    "raw_data": raw_data[:4000],
                                    "quarantined_at": now,
                                },
                                ensure_ascii=False,
                            ),
                            now,
                        ),
                    )
                    placeholder = QueuedCompensationOrder(
                        id=row_id,
                        source="spot",
                        symbol=sym,
                        action="BUY",
                        leg_type="spot",
                        leg_index=0,
                        quantity=1,
                        budget_cap_usd=0.0,
                        original_trigger_price=0.01,
                        status="failed",
                        reason="帳本資料損毀自動隔離",
                        resolution_note=f"帳本資料損毀已自動隔離（原狀態 {old_status}；原資料已備份至 kv_store）",
                        created_at=created,
                        resolved_at=now,
                    )
                    conn.execute(
                        "UPDATE compensation_queue SET status = 'failed', data = ? WHERE id = ?",
                        (placeholder.model_dump_json(), row_id),
                    )
                    quarantined.append(
                        {
                            "id": row_id,
                            "symbol": sym,
                            "old_status": old_status,
                            "error": str(exc),
                        }
                    )
        return quarantined

    def list_compensation_orders(
        self, status: Optional[str] = None, limit: int = 100
    ) -> list[QueuedCompensationOrder]:
        """`status=None`: EVERY active row (queued / processing / legacy resting_limit — never truncated, so a live
        intent can always be seen and cancelled) followed by the latest `limit` finished rows (red-team P1-17)."""
        with self._tx() as conn:
            if status:
                rows = conn.execute(
                    "SELECT id, data FROM compensation_queue WHERE status = ? ORDER BY created_at DESC",
                    (status,),
                ).fetchall()
            else:
                rows = conn.execute(
                    "SELECT id, data FROM compensation_queue WHERE status IN ('queued', 'processing', 'resting_limit') "
                    "ORDER BY created_at DESC"
                ).fetchall()
                rows = list(rows) + list(
                    conn.execute(
                        "SELECT id, data FROM compensation_queue "
                        "WHERE status NOT IN ('queued', 'processing', 'resting_limit') "
                        "ORDER BY created_at DESC LIMIT ?",
                        (max(int(limit), 0),),
                    ).fetchall()
                )
            out: list[QueuedCompensationOrder] = []
            for r in rows:
                try:
                    out.append(QueuedCompensationOrder.model_validate_json(r["data"]))
                except Exception:
                    logger.exception(
                        "Skipping corrupt compensation_queue row id=%s in %s",
                        r["id"],
                        self._active_mode,
                    )
            return out

    def get_compensation_order(self, comp_id: str) -> Optional[QueuedCompensationOrder]:
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM compensation_queue WHERE id = ?", (comp_id,)
            ).fetchone()
            return QueuedCompensationOrder.model_validate_json(row["data"]) if row else None

    def claim_compensation_order(self, comp_id: str, expected_status: str) -> bool:
        """Atomically claim a queued/resting compensation order (keeps column AND JSON in sync)."""
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM compensation_queue WHERE id = ? AND status = ?",
                (comp_id, expected_status),
            ).fetchone()
            if not row:
                return False
            item = QueuedCompensationOrder.model_validate_json(row["data"])
            item.status = "processing"
            cur = conn.execute(
                "UPDATE compensation_queue SET status = 'processing', data = ? WHERE id = ? AND status = ?",
                (item.model_dump_json(), comp_id, expected_status),
            )
            return cur.rowcount == 1

    def save_compensation_order(
        self, item: QueuedCompensationOrder
    ) -> QueuedCompensationOrder:
        if not item.created_at:
            item.created_at = utc_now_iso()
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO compensation_queue(id, symbol, status, data, created_at)
                VALUES (?, ?, ?, ?, ?)
                ON CONFLICT(id) DO UPDATE SET
                    status = excluded.status,
                    data = excluded.data
                """,
                (item.id, item.symbol, item.status, item.model_dump_json(), item.created_at),
            )
        return item

    def update_compensation_order_if_status(
        self, item: QueuedCompensationOrder, expected_status: str
    ) -> bool:
        """Conditionally update a compensation order ONLY when persisted `status == expected_status`,
        so unclaimed pre-check branches can NEVER overwrite a finalized/failed/cancelled row.
        """
        with self._tx() as conn:
            cur = conn.execute(
                "UPDATE compensation_queue SET status = ?, data = ? WHERE id = ? AND status = ?",
                (item.status, item.model_dump_json(), item.id, expected_status),
            )
            return cur.rowcount == 1

    def cancel_compensation_orders_for_bot(
        self,
        bot_id: str,
        note: str,
        action: Optional[str] = None,
        leg_type: Optional[str] = None,
        leg_index: Optional[int] = None,
    ) -> int:
        active = self.list_compensation_orders(status="queued") + self.list_compensation_orders(
            status="resting_limit"
        )
        now = utc_now_iso()
        cnt = 0
        for item in active:
            if item.bot_id != bot_id:
                continue
            if action is not None and item.action != action:
                continue
            if leg_type is not None and item.leg_type != leg_type:
                continue
            if leg_index is not None and item.leg_index != leg_index:
                continue
            item.status = "cancelled_user"
            item.resolution_note = note
            item.resolved_at = now
            self.save_compensation_order(item)
            cnt += 1
        return cnt

    def has_queued_compensation_for_leg(
        self, bot_id: str, action: str, leg_type: str, leg_index: int
    ) -> bool:
        active = (
            self.list_compensation_orders(status="queued")
            + self.list_compensation_orders(status="resting_limit")
            + self.list_compensation_orders(status="processing")
        )
        for item in active:
            if (
                item.bot_id == bot_id
                and item.action == action
                and item.leg_type == leg_type
                and item.leg_index == leg_index
            ):
                return True
        return False

    # ---------- Custom Thematic ETFs ----------

    def list_custom_etfs(self) -> list[CustomETF]:
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT data FROM custom_etfs ORDER BY created_at DESC"
            ).fetchall()
            return [CustomETF.model_validate_json(r["data"]) for r in rows]

    def list_custom_etfs_safe(self) -> tuple[list[CustomETF], list[dict[str, str]]]:
        """Load all valid custom ETFs while reporting corrupt rows WITHOUT overwriting or deleting them."""
        valid: list[CustomETF] = []
        corrupt: list[dict[str, str]] = []
        with self._tx() as conn:
            rows = conn.execute(
                "SELECT id, ticker, data FROM custom_etfs ORDER BY created_at DESC"
            ).fetchall()
            for r in rows:
                try:
                    valid.append(CustomETF.model_validate_json(r["data"]))
                except Exception as exc:
                    logger.exception(
                        "Skipping corrupt custom_etf row id=%s ticker=%s in %s (left intact on disk)",
                        r["id"],
                        r["ticker"],
                        self._active_mode,
                    )
                    corrupt.append(
                        {
                            "etf_id": str(r["id"] or ""),
                            "ticker": str(r["ticker"] or ""),
                            "error": str(exc),
                        }
                    )
        return valid, corrupt

    def get_custom_etf(self, etf_id: str) -> Optional[CustomETF]:
        with self._tx() as conn:
            row = conn.execute(
                "SELECT data FROM custom_etfs WHERE id = ?", (etf_id,)
            ).fetchone()
            return CustomETF.model_validate_json(row["data"]) if row else None

    def get_custom_etf_checked(self, etf_id: str) -> Optional[CustomETF]:
        """Return None ONLY when the row does not exist; raise CorruptRowError if persisted JSON is unreadable."""
        with self._tx() as conn:
            row = conn.execute(
                "SELECT id, ticker, data FROM custom_etfs WHERE id = ?", (etf_id,)
            ).fetchone()
            if not row:
                return None
            try:
                return CustomETF.model_validate_json(row["data"])
            except Exception as exc:
                raise CorruptRowError(
                    "custom_etfs", str(row["id"] or etf_id), exc, label=str(row["ticker"] or "")
                ) from exc

    def get_bot_checked(self, bot_id: str) -> Optional[BotConfig]:
        """Return None ONLY when the row does not exist; raise CorruptRowError if persisted JSON is unreadable."""
        with self._tx() as conn:
            row = conn.execute(
                "SELECT id, symbol, data FROM bots WHERE id = ?", (bot_id,)
            ).fetchone()
            if not row:
                return None
            try:
                return BotConfig.model_validate_json(row["data"])
            except Exception as exc:
                raise CorruptRowError(
                    "bots", str(row["id"] or bot_id), exc, label=str(row["symbol"] or "")
                ) from exc

    def save_custom_etf(self, etf: CustomETF) -> CustomETF:
        now = utc_now_iso()
        if not etf.created_at:
            etf.created_at = now
        etf.updated_at = now
        payload = etf.model_dump_json()
        # P0-1: Round-trip validate serialized JSON BEFORE writing to SQLite so an unloadable row can NEVER be saved!
        CustomETF.model_validate_json(payload)
        with self._tx() as conn:
            conn.execute(
                """
                INSERT INTO custom_etfs(id, ticker, data, created_at, updated_at)
                VALUES (?, ?, ?, ?, ?)
                ON CONFLICT(id) DO UPDATE SET
                    ticker = excluded.ticker,
                    data = excluded.data,
                    updated_at = excluded.updated_at
                """,
                (etf.id, etf.ticker, payload, etf.created_at, etf.updated_at),
            )
        return etf

    def delete_custom_etf(self, etf_id: str) -> bool:
        with self._tx() as conn:
            cur = conn.execute("DELETE FROM custom_etfs WHERE id = ?", (etf_id,))
            return cur.rowcount > 0

    def get_archived_custom_etf_realized_pnl_usd(self) -> float:
        raw = self.get_kv("archived_custom_etf_realized_pnl_usd")
        if not raw:
            return 0.0
        try:
            return round(float(raw), 2)
        except Exception:
            return 0.0

    def add_archived_custom_etf_realized_pnl_usd(self, delta_usd: float) -> float:
        cur = self.get_archived_custom_etf_realized_pnl_usd()
        nxt = round(cur + float(delta_usd), 2)
        self.set_kv("archived_custom_etf_realized_pnl_usd", f"{nxt:.2f}")
        return nxt

    def get_custom_etf_open_hold_et_date(self, etf_id: str, symbol: str) -> str:
        """R3-P3-2: Return the effective ET market date when the current open Custom ETF position
        for `(etf_id, symbol)` started accumulating (resets whenever shares return to 0).
        Returns `""` if no fill history exists for the current holding.
        """
        sym = (symbol or "").upper().strip()
        if not etf_id or not sym:
            return ""
        with self._tx() as conn:
            rows = conn.execute(
                """
                SELECT f.action, f.delta_qty, f.created_at
                FROM order_fills f
                JOIN orders o ON o.id = f.order_id
                WHERE o.bot_id = ?
                  AND UPPER(f.symbol) = ?
                  AND json_extract(o.data, '$.leg_type') = 'custom_etf'
                ORDER BY f.created_at ASC, f.rowid ASC
                """,
                (etf_id, sym),
            ).fetchall()
        running_qty = 0
        open_since_iso = ""
        for r in rows:
            act = str(r["action"] or "").upper()
            dq = int(r["delta_qty"] or 0)
            if act == "BUY" and dq > 0:
                if running_qty <= 0:
                    open_since_iso = str(r["created_at"] or "")
                running_qty += dq
            elif act == "SELL" and dq > 0:
                running_qty = max(running_qty - dq, 0)
                if running_qty == 0:
                    open_since_iso = ""
        return (
            effective_market_date_from_iso(
                open_since_iso, market=account_market(self._active_mode)
            )
            if running_qty > 0 and open_since_iso
            else ""
        )

    # ---------- Persistent Stock Split History (Global Config DB, Merge-Only) ----------

    def merge_stock_splits(
        self,
        symbol: str,
        splits: list[tuple[str, float]],
        synced_et_date: str,
    ) -> None:
        """R3-P2-1 / R4-P3-3: Merge Yahoo split events into the shared global config DB WITHOUT deleting
        older >2y persisted splits — EXCEPT when Yahoo corrects a split date (same ratio within <=5 calendar
        days of a stored event whose old date is absent from the latest Yahoo response), replacing the old
        date cleanly so a date correction is NEVER double-counted!
        """
        sym = (symbol or "").upper().strip()
        sync_d = (synced_et_date or "").strip()
        if not sym:
            return
        clean_incoming: list[tuple[str, float]] = []
        for s_date, ratio in splits or []:
            sd = str(s_date or "").strip()
            try:
                r_val = float(ratio)
            except Exception:
                continue
            if (
                len(sd) == 10
                and sd[4] == "-"
                and sd[7] == "-"
                and math.isfinite(r_val)
                and r_val > 0
                and abs(r_val - 1.0) > 1e-6
            ):
                clean_incoming.append((sd, r_val))

        now = utc_now_iso()
        with self._config_tx() as conn:
            if clean_incoming:
                existing_rows = conn.execute(
                    "SELECT split_date, ratio FROM stock_splits WHERE symbol = ?",
                    (sym,),
                ).fetchall()
                incoming_dates = {sd for sd, _ in clean_incoming}
                to_replace: set[str] = set()
                for new_sd, new_r in clean_incoming:
                    try:
                        new_dt = date.fromisoformat(new_sd)
                    except Exception:
                        continue
                    for r in existing_rows:
                        old_sd = str(r["split_date"])
                        old_r = float(r["ratio"])
                        if old_sd == new_sd or old_sd in incoming_dates:
                            continue
                        if abs(old_r - new_r) / max(abs(new_r), 1e-9) <= 0.001:
                            try:
                                old_dt = date.fromisoformat(old_sd)
                            except Exception:
                                continue
                            if abs((new_dt - old_dt).days) <= 5:
                                to_replace.add(old_sd)
                for old_sd in to_replace:
                    conn.execute(
                        "DELETE FROM stock_splits WHERE symbol = ? AND split_date = ?",
                        (sym, old_sd),
                    )
            for sd, r_val in clean_incoming:
                conn.execute(
                    """
                    INSERT INTO stock_splits(symbol, split_date, ratio, updated_at)
                    VALUES (?, ?, ?, ?)
                    ON CONFLICT(symbol, split_date) DO UPDATE SET
                        ratio = excluded.ratio,
                        updated_at = excluded.updated_at
                    """,
                    (sym, sd, r_val, now),
                )
            if sync_d:
                conn.execute(
                    """
                    INSERT INTO stock_split_sync(symbol, synced_et_date, synced_at_utc)
                    VALUES (?, ?, ?)
                    ON CONFLICT(symbol) DO UPDATE SET
                        synced_et_date = CASE
                            WHEN excluded.synced_et_date > stock_split_sync.synced_et_date
                            THEN excluded.synced_et_date
                            ELSE stock_split_sync.synced_et_date
                        END,
                        synced_at_utc = excluded.synced_at_utc
                    """,
                    (sym, sync_d, now),
                )

    def get_stock_splits(self, symbol: str) -> tuple[list[tuple[str, float]], str]:
        """Return `(sorted_splits, synced_et_date)` from the global config DB."""
        sym = (symbol or "").upper().strip()
        if not sym:
            return [], ""
        with self._config_tx() as conn:
            split_rows = conn.execute(
                "SELECT split_date, ratio FROM stock_splits WHERE symbol = ? ORDER BY split_date ASC",
                (sym,),
            ).fetchall()
            sync_row = conn.execute(
                "SELECT synced_et_date FROM stock_split_sync WHERE symbol = ?",
                (sym,),
            ).fetchone()
        splits = [(str(r["split_date"]), float(r["ratio"])) for r in split_rows]
        sync_d = str(sync_row["synced_et_date"]) if sync_row else ""
        return splits, sync_d

    def load_all_stock_splits(
        self,
    ) -> tuple[dict[str, list[tuple[str, float]]], dict[str, str]]:
        """Hydrate all persisted stock splits and sync dates from the global config DB."""
        splits_by_sym: dict[str, list[tuple[str, float]]] = {}
        sync_by_sym: dict[str, str] = {}
        with self._config_tx() as conn:
            split_rows = conn.execute(
                "SELECT symbol, split_date, ratio FROM stock_splits ORDER BY symbol ASC, split_date ASC"
            ).fetchall()
            sync_rows = conn.execute(
                "SELECT symbol, synced_et_date FROM stock_split_sync"
            ).fetchall()
        for r in split_rows:
            sym = str(r["symbol"]).upper().strip()
            splits_by_sym.setdefault(sym, []).append((str(r["split_date"]), float(r["ratio"])))
        for r in sync_rows:
            sym = str(r["symbol"]).upper().strip()
            sync_by_sym[sym] = str(r["synced_et_date"] or "").strip()
        return splits_by_sym, sync_by_sym
