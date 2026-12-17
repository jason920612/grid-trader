"""Core Pydantic data models for the Wide-Grid Trading System."""

from __future__ import annotations

import hashlib
import re
from decimal import Decimal, ROUND_HALF_EVEN
from typing import Annotated, Any, Literal, Optional
from pydantic import BaseModel, PrivateAttr, ConfigDict, Field, field_validator, model_serializer, model_validator

SYMBOL_RE = re.compile(r"^[A-Z0-9][A-Z0-9.\-]{0,11}$")


def _check_utf8_no_surrogates(val: object) -> None:
    """R7/R8 P2-1: Iterative stack-based UTF-8 surrogate & nesting-depth guard (zero RecursionError!)."""
    stack: list[tuple[object, int]] = [(val, 0)]
    while stack:
        x, depth = stack.pop()
        if depth > 32:
            raise ValueError("資料巢狀層數過深")
        if isinstance(x, str):
            try:
                x.encode("utf-8")
            except UnicodeEncodeError as exc:
                raise ValueError("字串包含無效的 Unicode 代理字元，請重新輸入") from exc
        elif isinstance(x, dict):
            stack.extend((y, depth + 1) for kv in x.items() for y in kv)
        elif isinstance(x, (list, tuple)):
            stack.extend((y, depth + 1) for y in x)


class StrictModel(BaseModel):
    """P1-8 / R7 P2-1: Reject NaN / Inf / -Inf AND invalid UTF-16 lone surrogates across ALL API requests and persisted state records."""

    model_config = ConfigDict(allow_inf_nan=False)

    @model_validator(mode="before")
    @classmethod
    def _reject_lone_surrogates(cls, data: object) -> object:
        _check_utf8_no_surrogates(data)
        return data


def _validate_symbol(v: str) -> str:
    clean = (v or "").upper().strip()
    if not SYMBOL_RE.match(clean):
        raise ValueError("標的代號格式無效（僅允許 1~12 碼英數、點或連字號）")
    return clean


StrategyType = Literal["wide_grid", "core_dca"]
ExecutionMode = Literal["full_auto"]
AnchorMode = Literal["deep_dip", "swing_high"]
BotStatus = Literal["monitoring", "holding", "trailing", "paused"]
ColorScheme = Literal["us", "tw"]
MarketType = Literal["US", "TW"]
CurrencyType = Literal["USD", "TWD"]
TifType = Literal["DAY", "ATC", "ROD", "IOC", "FOK"]
BrokerType = Literal[
    "paper",
    "shioaji_sim",
    "shioaji_live",
    "ibkr",
    "paper_tw",
    "shioaji_tw_sim",
    "shioaji_tw_live",
]


class CostOwner(StrictModel):
    # Ledger-only gross principal. Legacy rows reconstruct it once, before the next fill.
    pure_cost: Optional[float] = Field(default=None, ge=0)

    @model_serializer(mode="wrap")
    def _principal_for_ledger(self, handler, info):
        data = handler(self)
        if not (info.context or {}).get("ledger") or self.pure_cost is None:
            data.pop("pure_cost", None)
        return data


class CustomETFConstituent(CostOwner):
    model_config = ConfigDict(allow_inf_nan=False, validate_assignment=True)

    symbol: str
    name_zh: str = ""
    role: str = ""
    target_weight_pct: float = Field(ge=0.01, le=100.0)
    shares: int = Field(default=0, ge=0)
    avg_cost: float = Field(default=0.0, ge=0.0)
    total_cost_basis: float = Field(default=0.0, ge=0.0)
    realized_pnl_usd: float = 0.0
    fees_paid_usd: float = 0.0

    @field_validator("symbol")
    @classmethod
    def check_symbol(cls, v: str) -> str:
        return _validate_symbol(v)

    @field_validator("target_weight_pct")
    @classmethod
    def round_weight(cls, v: float) -> float:
        r = round(float(v), 2)
        if r < 0.01 or r > 100.0:
            raise ValueError("目標權重須介於 0.01% 至 100% 之間")
        return r


class BotETFConstituent(CustomETFConstituent):
    """A bot's own holding of one constituent. Unlike the ETF itself it may be 0%: dropped by the ETF, not yet sold."""

    target_weight_pct: float = Field(ge=0.0, le=100.0)

    @field_validator("target_weight_pct")
    @classmethod
    def round_weight(cls, v: float) -> float:
        return round(float(v), 2)


class ETFBasketLeg(StrictModel):
    """One constituent of a Custom ETF bot tranche / take-profit tier.

    Before the basket fires this is only an estimate. Once fired, `planned_shares` is the order target and what is
    still missing is always derived from fills + live orders + queued rows, never from a separate counter.
    """

    symbol: str
    name_zh: str = ""
    target_weight_pct: float = 0.0
    est_price: float = 0.0
    est_cost_usd: float = 0.0
    planned_shares: int = 0
    filled_shares: int = 0
    filled_value_usd: float = 0.0
    attempts: int = 0
    last_error: str = ""
    # Non-transient stop (kill switch, sell-only, cash, pause): resumes only if the NAV trigger is hit again
    halt_reason: str = ""
    # User cancelled this constituent: never re-send it during this trading date
    user_hold_date: Optional[str] = None


class TrancheState(StrictModel):
    index: int  # 1, 2, 3
    weight_pct: float
    drop_pct: float  # drawdown % from anchor price
    trigger_price: float
    allocated_usd: float
    planned_shares: int
    filled_shares: int = 0
    fill_price: Optional[float] = None
    filled_at: Optional[str] = None
    staged_order_id: Optional[str] = None
    staged_at: Optional[str] = None
    distance_pct: Optional[float] = None
    # User manually cancelled this leg's order: never auto re-send it until after this trading date
    user_hold_date: Optional[str] = None
    # Wave 2 (A1) "立即進場第 1 批": buy at up to reference x (1 + cap%) every trading day until filled (never given up).
    # Day 1 reference = the creation price; later days = that day's previous close (re-computed each day).
    immediate_cap_pct: Optional[float] = None
    immediate_anchor_price: Optional[float] = None
    immediate_anchor_date: Optional[str] = None
    # Custom ETF bots only: per-constituent plan / progress of this basket
    etf_legs: list[ETFBasketLeg] = Field(default_factory=list)
    etf_basket_id: Optional[str] = None
    etf_fired_date: Optional[str] = None  # trading date the basket was first sent for (missing legs refill across days)
    etf_fired_nav: Optional[float] = None
    status: Literal[
        "waiting",
        "staged",
        "submitted",
        "cancel_pending",
        "unknown",
        "pending_approval",  # legacy rows only; healed on load by BotConfig
        "filled",
        "skipped",
    ] = "waiting"


class TakeProfitTierState(StrictModel):
    tier: int  # 1, 2, 3 (3 = trailing stop)
    label: str
    target_profit_pct: Optional[float] = None  # None for trailing tier
    trailing_drop_pct: Optional[float] = None  # Set for tier 3
    sell_ratio_pct: float
    planned_shares: int = 0
    target_price: Optional[float] = None
    filled_shares: int = 0
    fill_price: Optional[float] = None
    filled_at: Optional[str] = None
    staged_order_id: Optional[str] = None
    staged_at: Optional[str] = None
    distance_pct: Optional[float] = None
    # P0-1 / P0-2: Persist trailing-stop reprice state & ET session date on Tier 3 itself
    reprice_attempts: int = 0
    reprice_anchor_price: Optional[float] = None
    pending_reprice: bool = False
    reprice_et_date: Optional[str] = None
    reprice_cooldown_until: Optional[str] = None
    # User manually cancelled this leg's order: never auto re-send it until after this trading date
    user_hold_date: Optional[str] = None
    # Wave 2 (A2): Tier 3 protective exit in progress (status `exiting`); survives restarts, cancels and the close
    exit_active: bool = False
    # Custom ETF bots only: per-constituent plan / progress of this basket
    etf_legs: list[ETFBasketLeg] = Field(default_factory=list)
    etf_basket_id: Optional[str] = None
    etf_fired_date: Optional[str] = None  # trading date the basket was first sent for (missing legs refill across days)
    etf_fired_nav: Optional[float] = None
    status: Literal[
        "waiting",
        "staged",
        "submitted",
        "cancel_pending",
        "unknown",
        "armed",
        "exiting",
        "pending_approval",  # legacy rows only; healed on load by BotConfig
        "filled",
    ] = "waiting"


class BotConfig(CostOwner):
    id: str
    name: str
    symbol: str
    strategy_type: StrategyType = "wide_grid"
    execution_mode: ExecutionMode = "full_auto"
    anchor_mode: AnchorMode = "deep_dip"
    broker_mode: BrokerType = "paper"
    status: BotStatus = "monitoring"
    is_paused: bool = False
    # Sell-only mode: stop ALL automatic buying while take-profit / trailing-stop protection keeps running
    buy_paused: bool = False

    # Capital & sizing
    budget_usd: float = Field(gt=0)
    tranche_weights: list[float] = Field(default_factory=lambda: [25.0, 31.0, 44.0])
    # For swing_high mode: drawdown from reference_high (e.g. [6, 13, 21]).
    # For deep_dip mode: [0, 10, 20] -> T1 immediate/current dip, T2 -10% below T1, T3 -20% below T1.
    buy_drops_pct: list[float] = Field(default_factory=lambda: [0.0, 10.0, 20.0])

    # Sell / take-profit rules (wide_grid)
    tp1_pct: float = 18.0
    tp2_pct: float = 30.0
    trailing_stop_pct: float = 9.0
    skim_ratio_pct: float = 70.0  # % of realized profit skimmed to cashflow pool
    slippage_limit_pct: float = 0.3  # Limit price buffer when auto-sending LMT order
    auto_reset_cycle: bool = True

    # Dynamic state
    reference_high: float = 0.0
    t1_anchor_price: Optional[float] = None
    total_shares: int = 0
    avg_cost: float = 0.0
    total_cost_basis: float = 0.0
    trailing_high_price: float = 0.0
    trailing_armed: bool = False
    cycle_count: int = 1
    realized_profit_usd: float = 0.0
    skimmed_profit_usd: float = 0.0
    fees_paid_usd: float = 0.0
    # BUY-side reject backoff (only `other` rejections count / escalate / auto-cooldown)
    consecutive_rejects: int = 0
    reject_backoff_until: Optional[str] = None
    last_reject_reason: str = ""
    last_reject_category: str = ""
    # SELL-side (protective exits) reject backoff: independent, short, never pauses the bot
    sell_consecutive_rejects: int = 0
    sell_reject_backoff_until: Optional[str] = None
    # Safe self-recovery metadata: distinguish user manual pause from recoverable system cooldown
    # (`user` / `auto_reject_cooldown` / `corporate_action` = ex-rights / split / capital change awaiting confirmation)
    pause_reason: Optional[str] = None
    auto_resume_at: Optional[str] = None
    auto_recovery_attempts: int = 0
    # Wave 2 (A4): disposition stock needing prepayment -> new buys held (intent kept), resumes automatically
    disposition_buy_hold: bool = False
    # Phase 19 red-team P1-2 / P1-15: why buys were halted automatically (`corporate_action` = reference price moved
    # without a confirmed share-count change: buys stop, take-profit / trailing exits keep protecting the position)
    buy_pause_reason: Optional[str] = None
    # Human description of the last detected corporate action awaiting the user's confirmation (UI badge)
    corporate_action_note: str = ""

    tranches: list[TrancheState] = Field(default_factory=list)
    tp_tiers: list[TakeProfitTierState] = Field(default_factory=list)
    idempotency_key: Optional[str] = None

    # Custom ETF bot: `symbol` holds the ETF ticker, all prices above are synthetic NAV, and the shares this bot
    # owns live ONLY in `etf_constituents` (never mixed with CustomETF.constituents / ManualPosition / other bots).
    # `total_shares` / `total_cost_basis` are the sums over these rows.
    custom_etf_id: Optional[str] = None
    etf_constituents: list[BotETFConstituent] = Field(default_factory=list)

    created_at: str = ""
    updated_at: str = ""

    @field_validator("execution_mode", mode="before")
    @classmethod
    def _upgrade_legacy_execution_mode(cls, v: Any) -> Any:
        # Backward compatibility for pre-Phase-13 SQLite bot rows persisted with 'semi_auto'
        if v == "semi_auto":
            return "full_auto"
        return v

    @model_validator(mode="after")
    def _unlock_legacy_approval_legs(self) -> "BotConfig":
        # Pre-Phase-13 rows may hold legs locked in 'pending_approval'; nothing can approve them anymore,
        # so a leg left in that state would never trade (or stop out) again.
        for tr in self.tranches:
            if tr.status == "pending_approval":
                tr.status = "waiting"
        for tp in self.tp_tiers:
            if tp.status == "pending_approval":
                tp.status = "armed" if (tp.tier == 3 and self.trailing_armed) else "waiting"
        return self

    @model_validator(mode="after")
    def _sync_paused_flag(self) -> "BotConfig":
        # Keep independent is_paused flag synchronized with legacy status='paused'
        if self.status == "paused" and not self.is_paused:
            self.is_paused = True
        elif self.is_paused and self.status != "paused":
            self.status = "paused"
        return self


def _validate_bot_symbol(v: str, custom_etf_id: Optional[str]) -> str:
    """A Custom ETF bot takes its symbol from the ETF ticker, so the request may leave it blank."""
    return "" if (custom_etf_id and not (v or "").strip()) else _validate_symbol(v)


class CreateBotRequest(StrictModel):
    name: Optional[str] = None
    custom_etf_id: Optional[str] = Field(default=None, max_length=80)
    symbol: str = ""
    strategy_type: StrategyType = "wide_grid"
    execution_mode: ExecutionMode = "full_auto"
    anchor_mode: AnchorMode = "deep_dip"
    budget_usd: float = Field(gt=100)
    tranche_weights: list[float] = Field(default_factory=lambda: [25.0, 31.0, 44.0])
    buy_drops_pct: list[float] = Field(default_factory=lambda: [0.0, 10.0, 20.0])
    tp1_pct: float = Field(default=18.0, gt=0, lt=500)
    tp2_pct: float = Field(default=30.0, gt=0, lt=1000)
    trailing_stop_pct: float = Field(default=9.0, gt=0, lt=95)
    skim_ratio_pct: float = Field(default=70.0, ge=0, le=100)
    slippage_limit_pct: float = Field(default=0.3, ge=0, le=10)
    reference_high: Optional[float] = None
    immediate_first_tranche: bool = False
    idempotency_key: Optional[str] = Field(default=None, max_length=128)

    @field_validator("execution_mode", mode="before")
    @classmethod
    def _reject_removed_semi_auto(cls, v: Any) -> Any:
        if v == "semi_auto":
            raise ValueError("已移除半自動人工放行模式，所有機器人皆由系統全自動送單；請重新整理頁面後再建立")
        return v

    @model_validator(mode="after")
    def check_grid_params(self) -> "CreateBotRequest":
        self.symbol = _validate_bot_symbol(self.symbol, self.custom_etf_id)
        if not self.tranche_weights or len(self.tranche_weights) != len(self.buy_drops_pct):
            raise ValueError("分批權重與下跌觸發百分比數量必須一致且至少 1 批")
        if any(w < 0 for w in self.tranche_weights) or sum(self.tranche_weights) <= 0:
            raise ValueError("分批資金權重不可為負數，且總和必須大於 0")
        if any(d < 0 or d >= 95 for d in self.buy_drops_pct):
            raise ValueError("下跌觸發百分比必須介於 0% 到 95% 之間")
        if self.strategy_type == "wide_grid" and self.tp2_pct <= self.tp1_pct:
            raise ValueError("第 2 階停利百分比必須大於第 1 階停利")
        return self


class UpdateBotRequest(StrictModel):
    name: Optional[str] = None
    execution_mode: Optional[ExecutionMode] = None
    anchor_mode: Optional[AnchorMode] = None
    status: Optional[BotStatus] = None
    budget_usd: Optional[float] = Field(default=None, gt=0)
    buy_drops_pct: Optional[list[float]] = None
    tp1_pct: Optional[float] = Field(default=None, gt=0, lt=500)
    tp2_pct: Optional[float] = Field(default=None, gt=0, lt=1000)
    trailing_stop_pct: Optional[float] = Field(default=None, gt=0, lt=95)
    skim_ratio_pct: Optional[float] = Field(default=None, ge=0, le=100)
    slippage_limit_pct: Optional[float] = Field(default=None, ge=0, le=10)
    reference_high: Optional[float] = Field(default=None, gt=0)
    buy_paused: Optional[bool] = None

    @field_validator("execution_mode", mode="before")
    @classmethod
    def _reject_removed_semi_auto(cls, v: Any) -> Any:
        if v == "semi_auto":
            raise ValueError("已移除半自動人工放行模式，所有機器人皆由系統全自動送單")
        return v

    @model_validator(mode="after")
    def check_update_params(self) -> "UpdateBotRequest":
        if self.buy_drops_pct is not None and any(d < 0 or d >= 95 for d in self.buy_drops_pct):
            raise ValueError("下跌觸發百分比必須介於 0% 到 95% 之間")
        if self.tp1_pct is not None and self.tp2_pct is not None and self.tp2_pct <= self.tp1_pct:
            raise ValueError("第 2 階停利百分比必須大於第 1 階停利")
        return self


class PreviewBotRequest(StrictModel):
    custom_etf_id: Optional[str] = Field(default=None, max_length=80)
    symbol: str = ""
    strategy_type: StrategyType = "wide_grid"
    anchor_mode: AnchorMode = "deep_dip"
    budget_usd: float = Field(gt=0)
    tranche_weights: list[float] = Field(default_factory=lambda: [25.0, 31.0, 44.0])
    buy_drops_pct: list[float] = Field(default_factory=lambda: [0.0, 10.0, 20.0])
    tp1_pct: float = Field(default=18.0, gt=0, lt=500)
    tp2_pct: float = Field(default=30.0, gt=0, lt=1000)
    trailing_stop_pct: float = Field(default=9.0, gt=0, lt=95)
    reference_high: Optional[float] = None
    current_price: Optional[float] = None
    slippage_limit_pct: float = Field(default=0.3, ge=0, le=10)

    @model_validator(mode="after")
    def check_preview_params(self) -> "PreviewBotRequest":
        self.symbol = _validate_bot_symbol(self.symbol, self.custom_etf_id)
        if not self.tranche_weights or len(self.tranche_weights) != len(self.buy_drops_pct):
            raise ValueError("分批權重與下跌觸發百分比數量必須一致且至少 1 批")
        if any(w < 0 for w in self.tranche_weights) or sum(self.tranche_weights) <= 0:
            raise ValueError("分批資金權重不可為負數，且總和必須大於 0")
        return self


class PendingSignal(StrictModel):
    """Read-only archive of pre-Phase-13 semi-auto signals; the engine never creates these anymore."""

    id: str
    bot_id: str
    bot_name: str
    symbol: str
    action: Literal["BUY", "SELL"]
    leg_type: Literal["tranche", "tp_tier", "manual"]
    leg_index: int
    cycle_count: Optional[int] = None
    reason: str
    quantity: int
    trigger_price: float
    limit_price: float
    estimated_notional: float
    estimated_fee: float
    taf_fee_usd: float = 0.0
    sec_fee_usd: float = 0.0
    tax_usd: float = 0.0
    total_fees_usd: float = 0.0
    net_settlement_usd: float = 0.0
    currency: CurrencyType = "USD"
    monthly_quota_warning: Optional[str] = None
    status: Literal["pending", "approved", "dismissed", "expired"] = "pending"
    created_at: str
    expires_at: Optional[str] = None
    resolved_at: Optional[str] = None


class FeeBreakdown(StrictModel):
    # A monthly rebate changes the fee quote, never the cash available before settlement.
    _tw_buy_reserve: Optional[float] = PrivateAttr(default=None)

    @property
    def buy_cash_reserve_net(self) -> float:
        return self.net_settlement_usd if self._tw_buy_reserve is None else self._tw_buy_reserve

    action: Literal["BUY", "SELL"]
    quantity: int
    unit_price: float
    gross_order_value_usd: float
    applied_fee_rate_pct: float
    is_overflow_rate: bool = False
    monthly_used_before_usd: float
    monthly_used_after_usd: float
    monthly_cap_usd: float
    commission_usd: float
    taf_fee_usd: float = 0.0
    sec_fee_usd: float = 0.0
    tax_usd: float = 0.0
    currency: CurrencyType = "USD"
    tw_lot_strategy: Optional[str] = None
    tw_lot_summary_zh: Optional[str] = None
    tw_saved_fee_twd: float = 0.0
    tw_legs: list[dict] = Field(default_factory=list)
    total_fees_usd: float
    net_settlement_usd: float  # BUY: total cash going OUT; SELL: net cash coming BACK
    cash_delta_usd: float  # Signed: -net_settlement for BUY, +net_settlement for SELL
    warning: Optional[str] = None


class ManualPosition(CostOwner):
    symbol: str
    shares: int
    avg_cost: float
    total_cost_basis: float
    realized_pnl_usd: float = 0.0
    updated_at: str = ""


class ManualRealizedPnLEntry(StrictModel):
    id: str
    order_id: str
    symbol: str
    shares_sold: int
    avg_cost: float
    sell_price: float
    gross_proceeds_usd: float
    fee_usd: float
    realized_pnl_usd: float
    created_at: str


# Both sides accept the same JSON integer contract, including legacy aliases.
SplitShares = Annotated[int, Field(strict=True, ge=0)]


class SpotOrderRequest(StrictModel):
    symbol: str
    action: Literal["BUY", "SELL"]
    order_type: Literal["LMT", "MKT"] = "LMT"
    tif: TifType = "DAY"
    quantity: int = Field(ge=0)
    limit_price: Optional[float] = None
    note: str = ""
    queue_for_open: bool = False  # True -> queue for RTH open compensation instead of immediate fill
    expected_immediate_shares: Optional[SplitShares] = None
    expected_deferred_shares: Optional[SplitShares] = None
    expected_deferred_trade_date: Optional[str] = None

    expected_immediate_quantity: Optional[SplitShares] = None
    expected_t1_deferred_quantity: Optional[SplitShares] = None
    expected_target_et_date: Optional[str] = None
    idempotency_key: Optional[str] = Field(default=None, max_length=128)

    @model_validator(mode="after")
    def validate_split_expectation(self):
        pairs = (
            ("expected_immediate_shares", "expected_immediate_quantity"),
            ("expected_deferred_shares", "expected_t1_deferred_quantity"),
            ("expected_deferred_trade_date", "expected_target_et_date"),
        )
        for canonical, alias in pairs:
            value, legacy = getattr(self, canonical), getattr(self, alias)
            if {canonical, alias} <= self.model_fields_set and value != legacy:
                raise ValueError("拆單確認欄位與舊版欄位不一致")
            if value is not None or legacy is not None:
                setattr(self, canonical, value if value is not None else legacy)
                setattr(self, alias, getattr(self, canonical))
        now, later, day = (getattr(self, field) for field, _ in pairs)
        if any(v is not None for v in (now, later, day)):
            if now is None or later is None or (later and not (day or "").strip()):
                raise ValueError("請完整提供本日與預約股數，預約股數大於零時須提供交易日")
        return self

    @field_validator("symbol")
    @classmethod
    def check_symbol(cls, v: str) -> str:
        return _validate_symbol(v)


class QueuedCompensationOrder(StrictModel):
    id: str
    source: Literal["bot", "spot", "custom_etf"]
    bot_id: Optional[str] = None
    bot_name: Optional[str] = None
    symbol: str
    action: Literal["BUY", "SELL"]
    order_type: Literal["LMT", "MKT"] = "LMT"
    leg_type: Literal["tranche", "tp_tier", "spot", "custom_etf", "manual_bot"]
    leg_index: int = 0
    cycle_count: Optional[int] = None
    etf_basket_id: Optional[str] = None
    # Wave 2 (A1/A9/A11): a manual intent survives the close, gaps, price bands, cash shortfalls and T+0 locks.
    # Each unfilled trading day rolls it into a fresh row (`{intent_id}-dN`) until filled, cancelled in GridTrader,
    # or `intent_max_days` real trading days are used (0 = no limit, e.g. bot legs).
    intent_id: Optional[str] = None
    intent_days_used: int = 0
    intent_max_days: int = 0
    intent_origin_date: Optional[str] = None
    # `ref_plus_pct`: BUY cap = that day's reference (previous close) x (1 + max_chase_pct), re-computed every day
    # `best_open`: off-hours manual MKT order — fills at market open's best live price (L1 book / NBBO + auto reprice)
    cap_mode: Literal["fixed", "ref_plus_pct", "best_open"] = "fixed"
    # Machine-readable reason the intent is waiting (UI): gap_wait / cash_wait / band_wait / t1_locked /
    # disposition_buy_hold / disposition_reserve_failed / market_closed
    wait_code: str = ""
    etf_trade_action: Optional[Literal["BUY", "SELL", "REBALANCE"]] = None
    # Custom ETF bot rows (source="bot"): handled by the basket processor, never by the single-symbol one
    custom_etf_id: Optional[str] = None
    # Phase 19 red-team P1-8: day-rollover dedupe — every expired order (whole lot / odd lot leg) whose unfilled
    # remainder was already added to this row (so two legs of one intent roll into ONE row, never twice)
    rolled_order_ids: list[str] = Field(default_factory=list)
    is_gap_fill: bool = False  # same-day refill of a constituent that failed while the rest of the basket went out
    retry_count: int = 0
    next_retry_at: Optional[str] = None
    is_trailing_stop: bool = False
    quantity: int
    planned_exec_qty: Optional[int] = None
    budget_cap_usd: float = 0.0
    basket_budget_usd: Optional[float] = Field(default=None, exclude_if=lambda value: value is None)
    original_trigger_price: float
    max_chase_pct: float = 2.0
    max_drop_pct: float = 2.0
    max_buy_limit_price: Optional[float] = None
    min_sell_floor_price: Optional[float] = None
    resting_limit_price: Optional[float] = None
    rested_during_real_rth: bool = False
    rested_et_date: Optional[str] = None
    cash_deferred: bool = False
    slippage_limit_pct: float = 0.3
    tif: TifType = "DAY"
    execution_mode: ExecutionMode = "full_auto"
    reason: str
    note: str = ""
    queued_session: str = "pre_market"
    scheduled_open_tw: str = ""
    # Exact trading date this reservation was made for; it must never fire on any later session
    target_et_date: Optional[str] = None
    status: Literal[
        "queued",
        "processing",
        "resting_limit",  # legacy rows only (software "fake" resting limit): migrated back to `queued` on load
        "executed",
        "converted_to_signal",
        "cancelled_gap_chase",  # legacy rows only: gaps never cancel an intent anymore
        "cancelled_gap_drop",  # legacy rows only
        "expired_unfilled",
        "cancelled_user",
        "failed",
    ] = "queued"
    resolution_note: str = ""
    created_at: str = ""
    resolved_at: Optional[str] = None

    @field_validator("execution_mode", mode="before")
    @classmethod
    def _upgrade_legacy_comp_execution_mode(cls, v: Any) -> Any:
        # Backward compatibility for pre-Phase-13 SQLite compensation rows persisted with 'semi_auto'
        if v == "semi_auto":
            return "full_auto"
        return v


def ledger_raw(value: float) -> int:
    """Four-decimal fixed-point value used by the shared C++ ledger."""
    return int((Decimal(str(value)) * 10000).to_integral_value(rounding=ROUND_HALF_EVEN))


class OrderRecord(StrictModel):
    id: str
    broker_order_id: str
    broker_type: BrokerType
    bot_id: Optional[str] = None
    bot_name: Optional[str] = None
    leg_type: Optional[Literal["tranche", "tp_tier", "spot", "manual_bot", "custom_etf"]] = None
    leg_index: int = 0
    cycle_count: Optional[int] = None
    comp_id: Optional[str] = None
    # Custom ETF bot child orders: groups every constituent order of one basket (profit is skimmed on the net)
    etf_basket_id: Optional[str] = None
    custom_etf_id: Optional[str] = None
    idempotency_key: Optional[str] = None
    symbol: str
    action: Literal["BUY", "SELL"]
    order_type: Literal["LMT", "MKT"] = "LMT"
    tif: TifType = "DAY"
    quantity: int
    filled_quantity: int = 0
    cum_filled_value_usd: float = 0.0
    booked_fee_usd: float = 0.0
    # P1-6: Track per-order cumulative booked realized profit & skimmed profit so SELL price corrections
    # recompute max(total_realized, 0) * skim_ratio and NEVER skim principal on losing trades!
    booked_realized_profit_usd: float = 0.0
    booked_skimmed_profit_usd: float = 0.0
    limit_price: float
    fill_price: Optional[float] = None
    tentative_fill_price: bool = False
    pricing_requires_deals: bool = False
    review_kind: Optional[Literal["cancel_unverified", "price_conflict", "deal_anomaly", "tentative_price"]] = None
    reject_category: Optional[str] = None
    fee_manually_verified: bool = False
    legacy_without_fills: bool = False
    manually_filled: bool = False
    manual_fill_reversed: bool = False
    manual_fill_snapshot_json: Optional[str] = None
    notional_usd: float
    fee_usd: float
    status: Literal[
        "pending_submit",
        "submitted",
        "partially_filled",
        "cancel_pending",
        "filled",
        "cancelled",
        "rejected",
        "unknown",
        "needs_review",
        # Engine-closed DAY/ROD order still working at the broker after the session close (filled part kept)
        "expired",
    ]
    submitted_et_date: Optional[str] = None
    effective_et_date: Optional[str] = None
    reprice_attempts: int = 0
    last_reprice_at: Optional[str] = None
    # Off-hours queued MKT -> open best-price auto-reprice state (cancel-confirmed-first, crash-safe)
    mkt_reprice_requested: bool = False
    mkt_reprice_done: bool = False
    mkt_reprice_anchor_price: Optional[float] = None
    cancel_attempts: int = 0
    last_cancel_error: Optional[str] = None
    next_cancel_retry_at: Optional[str] = None
    last_cancel_alert_at: Optional[str] = None
    last_fractional_qty: Optional[float] = None
    acknowledged_fractional_qty: Optional[float] = None
    # Phase 19 red-team P1-11: the user cancelled this order from GridTrader -> its intent ends here (never rolled to
    # the next trading day, whether the broker later confirms the cancel or the close expires it)
    user_cancel_requested: bool = False
    # Phase 19 red-team P2-1: the engine cancelled this order because its trading day was observed closed (typhoon);
    # once the order is terminal its manual intent is re-queued (no intent day consumed) -> `intent_closure_rolled`
    closure_cancel_date: Optional[str] = None
    intent_closure_rolled: Optional[str] = None
    note: str = ""
    created_at: str
    updated_at: Optional[str] = None


    def review_revision(self) -> dict[str, Any]:
        revision = {
            "order_id": self.id, "updated_at": self.updated_at or "", "status": self.status,
            "filled_qty": self.filled_quantity, "gross": ledger_raw(self.notional_usd),
            "fee": ledger_raw(self.booked_fee_usd), "cumulative": ledger_raw(self.cum_filled_value_usd),
            "fee_verified": self.fee_manually_verified, "tentative": self.tentative_fill_price,
            "reversed": self.manual_fill_reversed,
        }
        if self.manually_filled and self.manual_fill_snapshot_json is not None:
            revision["snapshot"] = hashlib.sha256(self.manual_fill_snapshot_json.encode()).hexdigest()
        return revision

    @model_serializer(mode="wrap")
    def _order_provenance(self, handler, info):
        data = handler(self)
        for field in ("fee_manually_verified", "legacy_without_fills", "pricing_requires_deals", "reject_category", "review_kind"):
            if not data.get(field):
                data.pop(field, None)
        context = info.context or {}
        if self.status != "needs_review":
            data.pop("review_kind", None)
        if not context.get("ledger") and (self.tentative_fill_price or self.pricing_requires_deals):
            data.setdefault("review_kind", "tentative_price")
        if not context.get("ledger") and (
            self.manually_filled or self.manual_fill_reversed or self.fee_manually_verified
            or self.tentative_fill_price or context.get("review_closed")
            or self.status in ("needs_review", "unknown", "cancel_pending", "pending_submit")
        ):
            data["review_revision"] = self.review_revision()
            data["fee_manually_verified"] = self.fee_manually_verified
        return data


class CashflowEntry(StrictModel):
    id: str
    bot_id: str
    bot_name: str
    symbol: str
    cycle_count: int
    tier_label: str
    shares_sold: int
    avg_cost: float
    sell_price: float
    gross_proceeds_usd: float
    fee_usd: float
    realized_profit_usd: float
    principal_returned_usd: float
    profit_skimmed_usd: float
    profit_compounded_usd: float
    created_at: str


class PoolAllocation(StrictModel):
    version: int = 1
    total_capital_usd: float = 77089.0
    core_stock_target_pct: float = 20.0
    emergency_reserve_target_pct: float = 30.0
    wide_grid_target_pct: float = 50.0
    # Actual balances
    emergency_cash_usd: float = 23127.0  # Held in bank USD deposit / SGOV
    broker_cash_usd: float = 53962.0  # Available USD in broker settlement account
    skimmed_cash_pool_usd: float = 0.0  # Cumulative realized profits skimmed out
    sgov_parked_usd: float = 0.0  # Idle grid cash parked in SGOV
    balance_confirmed: Optional[bool] = None


class PoolPatchRequest(StrictModel):
    expected_version: Optional[int] = None
    total_capital_usd: Optional[float] = Field(default=None, ge=0)
    core_stock_target_pct: Optional[float] = Field(default=None, ge=0, le=100)
    emergency_reserve_target_pct: Optional[float] = Field(default=None, ge=0, le=100)
    wide_grid_target_pct: Optional[float] = Field(default=None, ge=0, le=100)
    emergency_cash_usd: Optional[float] = Field(default=None, ge=0)
    broker_cash_usd: Optional[float] = None
    skimmed_cash_pool_usd: Optional[float] = Field(default=None, ge=0)
    sgov_parked_usd: Optional[float] = Field(default=None, ge=0)
    confirm_balance: Optional[bool] = None


US_FEE_FIELDS = frozenset({
    "monthly_fee_cap_usd", "fee_rate_pct", "overflow_fee_rate_pct", "overflow_min_fee_usd",
    "taf_fee_per_share_usd", "taf_max_fee_usd", "sec_fee_rate_per_million",
})


class AppSettings(StrictModel):
    def us_fee_settings(self) -> dict[str, float]:
        return self.model_dump(include=US_FEE_FIELDS)

    broker_type: BrokerType = "paper"
    account_label: str = ""
    color_scheme: ColorScheme = "us"
    kill_switch: bool = False
    fee_rate_pct: float = Field(default=0.08, ge=0.0, le=5.0)
    monthly_fee_cap_usd: float = Field(default=50000.0, ge=0.0, le=10_000_000.0)
    overflow_fee_rate_pct: float = Field(default=1.0, ge=0.0, le=10.0)  # SinoPac standard electronic fee cap above $50k/month
    overflow_min_fee_usd: float = Field(default=0.0, ge=0.0, le=500.0)
    taf_fee_per_share_usd: float = Field(default=0.000166, ge=0.0, le=0.05)  # FINRA TAF sell fee per share
    taf_max_fee_usd: float = Field(default=8.30, ge=0.0, le=100.0)
    sec_fee_rate_per_million: float = Field(default=0.0, ge=0.0, le=500.0)  # SEC Section 31 sell fee ($0 as of 2025/05)
    # Taiwan stock (TWSE / TPEx) brokerage fee & securities transaction tax settings
    tw_fee_discount: float = Field(default=0.2, ge=0.0, le=1.0)  # SinoPac 大戶投電子下單預設 2 折 (0.1425% × 0.2 = 0.0285%)
    tw_odd_lot_min_fee_twd: float = Field(default=1.0, ge=0.0, le=500.0)  # 盤中零股最低手續費 NT$1
    tw_common_lot_min_fee_twd: float = Field(default=20.0, ge=0.0, le=500.0)  # 整股最低手續費 NT$20
    tw_stock_tax_rate_pct: float = Field(default=0.3, ge=0.0, le=5.0)  # 一般個股賣出證交稅 0.3%
    tw_etf_tax_rate_pct: float = Field(default=0.1, ge=0.0, le=5.0)  # 股票型 ETF 賣出證交稅 0.1%（債券 ETF 00xxxB 依法免徵 0%）
    default_currency: Literal["USD", "TWD"] = "USD"
    # Off-hours 23h -> SinoPac RTH Open Compensation rules
    open_buffer_minutes: int = Field(default=2, ge=0, le=30)  # US only: wait N minutes after 09:30 ET (TW sends ROD from 08:30)
    # Wave 2 (A1): daily BUY cap for "immediate first tranche" / queued market BUY = reference x (1 + this %); a gap
    # above it NEVER cancels — the order rests at the cap and is re-placed every trading day (re-based on the new close)
    max_buy_gap_chase_pct: float = Field(default=2.0, ge=0.1, le=25.0)
    # Custom ETF take-profit legs rest no lower than fire price x (1 - this %) (never cancelled by a gap)
    max_sell_gap_drop_pct: float = Field(default=2.0, ge=0.1, le=25.0)
    protect_sell_avg_cost: bool = True  # Take-profit sell floor includes the round-trip cost (never a loss-making TP)
    enforce_rth_in_paper: bool = False  # Paper mode toggle to test strict RTH queueing
    # US only — Smart Proximity Staging (TW rests real ROD orders at every valid target from 08:30 instead)
    proximity_stage_pct: float = Field(default=0.8, ge=0.0, le=10.0)  # Only stage real broker LMT order when within <= 0.8% of target (0 = touch only)
    proximity_withdraw_pct: float = Field(default=2.0, ge=0.2, le=25.0)  # Auto-cancel staged LMT order if price recedes > 2.0% away
    approach_alert_pct: float = Field(default=2.5, ge=0.2, le=25.0)  # UI amber "逼近中" indicator distance (0 buying power locked)
    # Wave 2 (A5): the velocity brake was REMOVED (fast drops buy, fast spikes take profit). Fields kept only so old
    # persisted settings / clients still validate; the engine ignores them.
    velocity_guard_enabled: bool = False
    velocity_threshold_pct: float = Field(default=2.5, ge=0.5, le=25.0)  # Trigger brake if >= 2.5% move within velocity_window_minutes
    velocity_window_minutes: float = Field(default=5.0, ge=0.5, le=60.0)
    velocity_reversal_pct: float = Field(default=0.6, ge=0.1, le=10.0)  # Confirm bounce (+0.6% off trough) or pullback (-0.6% off peak)
    velocity_cooldown_minutes: float = Field(default=3.0, ge=0.5, le=60.0)  # Or unlock after N minutes of no new extreme
    # Periodic Broker Order / Position / Account Cash Reconciliation
    reconcile_interval_minutes: int = Field(default=5, ge=1, le=120)  # Periodic full position + cash balance API check interval
    cash_reconcile_tolerance_usd: float = Field(default=1.0, ge=0.0, le=100_000.0)  # Alert if broker cash differs beyond tolerance (USD or TWD)
    auto_sync_broker_cash: bool = False  # If True, auto-align broker_cash_usd when no open orders in flight
    # Anti-Default Buy Hard Gate (Prevent Settlement Default / Insufficient Buying Power)
    strict_live_balance_check: bool = True  # Fail-closed block BUY on real Live broker if USD balance API cannot be verified
    block_buy_on_cash_mismatch: bool = True  # Block new BUY if broker real USD cash is below local ledger beyond tolerance
    protect_active_bot_reserve: bool = True  # Reserve untriggered active bot grid budget against manual Spot / Custom ETF BUY
    buy_cash_buffer_pct: float = Field(default=0.0, ge=0.0, le=20.0)  # Extra cash safety buffer % above net BUY settlement cost
    # SinoPac Shioaji config (stored in encrypted SecretsStore outside SQLite, masked on read)
    shioaji_api_key: str = ""
    shioaji_secret_key: str = ""
    shioaji_ca_path: str = ""
    shioaji_ca_password: str = ""
    shioaji_person_id: str = ""
    shioaji_simulation: bool = True
    # Optional Telegram notifications
    telegram_bot_token: str = ""
    telegram_chat_id: str = ""
    # Optional simple access PIN (stored as PBKDF2 hash in access_pin_hash; legacy plaintext auto-migrated)
    access_pin: str = ""
    access_pin_hash: str = ""


class WatchlistItem(StrictModel):
    symbol: str
    name_zh: str
    theme: str
    category: Literal["wide_grid", "core_stock", "parking", "custom_etf"]
    price: float
    change_pct: float
    high_52w: float
    low_52w: float
    drawdown_pct: float
    tag: str
    is_simulated_override: bool = False
    source: str = ""
    is_stale: bool = False
    quote_unavailable: bool = False
    sparkline: list[float] = Field(default_factory=list)
    is_custom_etf: bool = False
    custom_etf_id: Optional[str] = None
    constituent_count: int = 0


class Quote(StrictModel):
    symbol: str
    price: float
    prev_close: float
    change_pct: float
    high_52w: float
    low_52w: float
    drawdown_pct: float
    timestamp: str
    source: str = "yahoo"
    is_override: bool = False
    is_stale: bool = False
    high_52w_is_live: bool = True
    extended_price: Optional[float] = None
    extended_change_pct: Optional[float] = None
    extended_session: Optional[Literal["pre", "post"]] = None
    extended_hours_supported: bool = False
    rth_session_ready: bool = True
    is_halted: bool = False
    tw_limit_down_locked: bool = Field(default=False, exclude=True)
    tw_limit_up_locked: bool = Field(default=False, exclude=True)
    split_adjusted_through_date: str = ""


class KBar(StrictModel):
    time: str  # YYYY-MM-DD
    open: float
    high: float
    low: float
    close: float
    volume: int


# ---------- Custom Thematic ETF (Self-Made Basket ETF) Models ----------


class CustomETF(StrictModel):
    model_config = ConfigDict(allow_inf_nan=False, validate_assignment=True)

    id: str
    ticker: str
    name: str
    theme_id: str = "custom"
    theme_label: str = "自訂主題"
    bipartisan_thesis: str = ""
    broker_mode: BrokerType = "paper"
    slippage_limit_pct: float = Field(default=0.35, ge=0.0, le=5.0)
    constituents: list[CustomETFConstituent] = Field(default_factory=list)
    base_nav: float = Field(default=100.0, gt=0.0)
    base_prices: dict[str, float] = Field(default_factory=dict)
    base_prices_date: str = ""
    base_prices_dates: dict[str, str] = Field(default_factory=dict)
    base_prices_sources: dict[str, str] = Field(default_factory=dict)
    base_prices_date_inferred: bool = False
    realized_pnl_usd: float = 0.0
    fees_paid_usd: float = 0.0
    idempotency_key: Optional[str] = None
    created_at: str = ""
    updated_at: str = ""

    @field_validator("ticker")
    @classmethod
    def check_ticker(cls, v: str) -> str:
        return _validate_symbol(v)


class CustomETFConstituentInput(StrictModel):
    symbol: str
    target_weight_pct: float = Field(ge=0.01, le=100.0)
    name_zh: str = Field(default="", max_length=60)
    role: str = Field(default="", max_length=60)

    @field_validator("symbol")
    @classmethod
    def check_symbol(cls, v: str) -> str:
        return _validate_symbol(v)

    @field_validator("target_weight_pct")
    @classmethod
    def round_weight(cls, v: float) -> float:
        r = round(float(v), 2)
        if r < 0.01 or r > 100.0:
            raise ValueError("成分股目標權重須介於 0.01% 至 100% 之間")
        return r


def _validate_etf_constituent_list(items: list[CustomETFConstituentInput]) -> list[CustomETFConstituentInput]:
    if len(items) < 2 or len(items) > 12:
        raise ValueError("自組 ETF 成分股數量須介於 2 至 12 檔之間")
    seen: set[str] = set()
    total_w = 0.0
    for c in items:
        if c.symbol in seen:
            raise ValueError(f"成分股 {c.symbol} 重複，每檔標的僅能出現一次")
        seen.add(c.symbol)
        total_w += float(c.target_weight_pct)
    if abs(total_w - 100.0) > 0.1:
        raise ValueError(f"成分股目標權重總和必須為 100%（目前為 {total_w:.2f}%）")
    return items


class CreateCustomETFRequest(StrictModel):
    ticker: str
    name: str = Field(min_length=1, max_length=60)
    theme_id: str = Field(default="custom", max_length=60)
    theme_label: str = Field(default="", max_length=60)
    bipartisan_thesis: str = Field(default="", max_length=400)
    slippage_limit_pct: float = Field(default=0.35, ge=0.0, le=5.0)
    constituents: list[CustomETFConstituentInput]
    idempotency_key: Optional[str] = Field(default=None, max_length=128)

    @field_validator("ticker")
    @classmethod
    def check_ticker(cls, v: str) -> str:
        return _validate_symbol(v)

    @field_validator("name")
    @classmethod
    def check_name(cls, v: str) -> str:
        clean = (v or "").strip()
        if not clean:
            raise ValueError("自組 ETF 名稱不可為空")
        return clean

    @model_validator(mode="after")
    def check_constituents(self) -> "CreateCustomETFRequest":
        _validate_etf_constituent_list(self.constituents)
        return self


class UpdateCustomETFRequest(StrictModel):
    name: Optional[str] = Field(default=None, min_length=1, max_length=60)
    slippage_limit_pct: Optional[float] = Field(default=None, ge=0.0, le=5.0)
    constituents: Optional[list[CustomETFConstituentInput]] = None
    allow_unverified_removal: bool = False

    @field_validator("name")
    @classmethod
    def check_name(cls, v: Optional[str]) -> Optional[str]:
        if v is None:
            return None
        clean = v.strip()
        if not clean:
            raise ValueError("自組 ETF 名稱不可為空")
        return clean

    @model_validator(mode="after")
    def check_constituents(self) -> "UpdateCustomETFRequest":
        if self.constituents is not None:
            _validate_etf_constituent_list(self.constituents)
        return self


class TradeCustomETFRequest(StrictModel):
    action: Literal["BUY", "SELL", "REBALANCE"]
    budget_usd: Optional[float] = Field(default=None, gt=0.0, le=100_000_000.0)
    sell_ratio_pct: Optional[float] = Field(default=None, gt=0.0, le=100.0)
    tif: TifType = "DAY"
    slippage_limit_pct: Optional[float] = Field(default=None, ge=0.0, le=5.0)
    note: str = Field(default="", max_length=200)
    queue_for_open: bool = False
    idempotency_key: Optional[str] = Field(default=None, max_length=128)

    @model_validator(mode="after")
    def check_trade_params(self) -> "TradeCustomETFRequest":
        if self.action == "BUY" and (self.budget_usd is None or self.budget_usd <= 0):
            raise ValueError("買進自組 ETF 必須填入大於 0 的投入金額")
        if self.action == "SELL" and (self.sell_ratio_pct is None or self.sell_ratio_pct <= 0):
            raise ValueError("賣出自組 ETF 必須填入 1%~100% 的賣出比例 (sell_ratio_pct)")
        return self
