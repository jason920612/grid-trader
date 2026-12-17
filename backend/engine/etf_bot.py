"""Strategy bots that trade a user's Custom ETF (a basket) as if it were one ordinary stock.

How it differs from a single-symbol bot, and why this is a separate module:
- Every price on the bot (triggers, average cost, take-profit lines, trailing high) is the ETF's synthetic NAV.
  Nothing can rest at the broker at a NAV price, so there is no proximity staging: the engine watches the NAV and
  sends the whole basket when a line is hit.
- Shares belong to the bot alone and live in `bot.etf_constituents`. They are never mixed with the ETF's manual
  holdings, manual spot positions or other bots.
- One trigger produces several orders, so a tranche / tier is a *basket* (`etf_basket_id`) of `etf_legs`.
  What still has to be sent is always derived (planned - filled - live orders - queued rows). There is no separate
  "gap" counter that a crash, a late fill or an external cancel could leave wrong.
"""

from __future__ import annotations

import json
import logging
import math
import time
import uuid
from dataclasses import dataclass, field
from datetime import datetime, timedelta, timezone
from typing import Any, Iterable, Literal, Optional, Union

from ..brokers.base import BrokerOrderRequest
from ..database import LIVE_ACCOUNT_IDS, CorruptRowError, utc_now_iso
from ..models import (
    AppSettings,
    BotConfig,
    BotETFConstituent,
    CashflowEntry,
    CreateBotRequest,
    CustomETF,
    CustomETFConstituent,
    ETFBasketLeg,
    OrderRecord,
    PreviewBotRequest,
    QueuedCompensationOrder,
    Quote,
    TakeProfitTierState,
    TrancheState,
    UpdateBotRequest,
)
from .calculator import (
    allocate, cents, decimal_amount, gross_after_sale, held_gross, ledger_number,
    TW_MAX_COMMON_SHARES_PER_ORDER,
    compute_tw_order_fees,
    compute_tp_tiers,
    compute_tranche_plan,
)
from .reject_classifier import classify_rejection, reject_label_zh
from .fill_accounting import InconsistentFill
from . import order_evidence as evidence
from .market_hours import MarketSessionInfo, target_trading_date_for_session
from .spot_receipt import dispatched_quantity, schedule_tw_comp
from .order_guards import (
    MutationCancelledError,
    _InsufficientFundsBlockedOrder,
    _KillSwitchBlockedOrder,
    check_mutation_cancelled,
)

logger = logging.getLogger(__name__)

BasketState = Union[TrancheState, TakeProfitTierState]
LegType = Literal["tranche", "tp_tier", "manual_bot"]

_UNCLEAR = ("pending_submit", "unknown", "needs_review")
MAX_GAP_RETRIES = 6
_RETRYABLE_REJECTS = {"system_maintenance", "rate_limited", "market_closed", "out_of_price_band"}
_HALT_REJECT = "券商拒單，停止補買"
_HALT_CAP = "補買已達重試上限"
_MIN_BUDGET_MARGIN = 1.02  # absorbs normal price drift between the preview and the actual trigger

_HALT_KILL = "帳號急停"
_HALT_PAUSED = "機器人暫停"
_HALT_BUY_PAUSED = "已停止加碼"
_HALT_SELLING = "停利賣出中，不反向買進"
_RESUMABLE_HALTS = {_HALT_KILL, _HALT_PAUSED, _HALT_BUY_PAUSED, _HALT_SELLING}


# ---------- Pure math ----------


@dataclass(frozen=True)
class LegSpec:
    symbol: str
    name_zh: str
    weight: float  # fraction of the basket, sums to 1
    price: float  # reference price
    limit_price: float  # worst price we would pay (slippage + tick)


def _buy_cost(qty: int, unit_price: float, fee_rate: float, min_fee: float) -> float:
    """Upper bound of the cash a buy needs, rounded up to the cent."""
    if qty <= 0:
        return 0.0
    gross = qty * unit_price
    return math.ceil((gross + max(gross * fee_rate, min_fee)) * 100.0 - 1e-6) / 100.0


def affordable_shares(budget: float, unit_price: float, fee_rate: float, min_fee: float) -> int:
    if budget <= 0 or unit_price <= 0:
        return 0
    qty = int(budget // unit_price)
    while qty > 0 and _buy_cost(qty, unit_price, fee_rate, min_fee) > budget + 1e-6:
        qty -= 1
    return qty


def _leg_reserve(spec, qty, fee_rate, min_fee, tw_settings):
    if tw_settings is None:
        return _buy_cost(qty, spec.limit_price, fee_rate, min_fee)
    return compute_tw_order_fees(
        "BUY", qty, spec.limit_price, spec.symbol, tw_fee_discount=tw_settings.tw_fee_discount,
        tw_odd_lot_min_fee_twd=tw_settings.tw_odd_lot_min_fee_twd,
        tw_common_lot_min_fee_twd=tw_settings.tw_common_lot_min_fee_twd,
    ).buy_cash_reserve_net


def plan_basket_buy(
    budget: float, specs: list[LegSpec], fee_rate: float, min_fee: float, *, keep_every_leg: bool = False,
    tw_settings: Optional[AppSettings] = None,
) -> list[ETFBasketLeg]:
    """Split one batch budget into whole shares by target weight.

    `keep_every_leg` is used at trigger time: prices moved since the bot was validated, so a constituent may have
    slipped just under one share. It then still gets 1 share, paid for by the legs most above their own budget.
    """
    def reserve(spec, qty):
        return _leg_reserve(spec, qty, fee_rate, min_fee, tw_settings)

    qtys = {}
    for spec in specs:
        cap = budget * spec.weight
        if tw_settings is None:
            qtys[spec.symbol] = affordable_shares(cap, spec.limit_price, fee_rate, min_fee)
            continue
        low, high = 0, int(cap // spec.limit_price) if spec.limit_price > 0 else 0
        while low < high:
            mid = (low + high + 1) // 2
            if reserve(spec, mid) <= cap + 1e-6:
                low = mid
            else:
                high = mid - 1
        qtys[spec.symbol] = low
    if keep_every_leg:
        by_sym = {s.symbol: s for s in specs}

        def cost(sym: str) -> float:
            return reserve(by_sym[sym], qtys[sym])

        for s in sorted(specs, key=lambda x: x.limit_price):
            if qtys[s.symbol] > 0 or s.limit_price <= 0:
                continue
            saved = dict(qtys)
            qtys[s.symbol] = 1
            while sum(cost(x) for x in qtys) > budget + 1e-6:
                donors = [x for x in qtys if qtys[x] > 1]
                if not donors:
                    break
                donor = max(donors, key=lambda x: cost(x) - budget * by_sym[x].weight)
                qtys[donor] -= 1
            if sum(cost(x) for x in qtys) > budget + 1e-6:
                qtys = saved  # cannot fit without overspending the batch
    return [
        ETFBasketLeg(
            symbol=s.symbol,
            name_zh=s.name_zh,
            target_weight_pct=round(s.weight * 100.0, 2),
            est_price=round(s.price, 4),
            est_cost_usd=reserve(s, qtys[s.symbol]),
            planned_shares=qtys[s.symbol],
        )
        for s in specs
    ]


def round_up_budget(amount: float, currency: str) -> float:
    step = 100.0 if currency == "TWD" else 10.0
    return math.ceil(amount * _MIN_BUDGET_MARGIN / step - 1e-9) * step


def allocate_rebalancing_sell(
    holdings: Iterable[tuple[str, int, int, float, float]], sell_ratio_pct: float
) -> dict[str, int]:
    """Whole shares to sell so the rest of the basket moves toward its target weights, without ever buying.

    `holdings`: (symbol, held_shares, sellable_shares, price, target_weight_pct).
    1. Dropped constituents (weight 0) go first.
    2. Then every constituent above its target in the *remaining* basket, scaled by how far above it is.
    3. Anything still short (shares locked in other orders) is spread over what is left.
    """
    rows = [(s, int(h), max(min(int(f), int(h)), 0), float(p), max(float(w), 0.0)) for s, h, f, p, w in holdings if h > 0 and p > 0]
    total_value = sum(h * p for _, h, _, p, _ in rows)
    total_shares = sum(h for _, h, _, _, _ in rows)
    ratio = min(max(sell_ratio_pct, 0.0), 100.0) / 100.0
    if total_value <= 0 or ratio <= 0:
        return {}
    if ratio >= 1.0:
        return {s: f for s, _, f, _, _ in rows if f > 0}

    target = total_value * ratio
    remaining = total_value - target
    cap = {s: f * p for s, _, f, p, _ in rows}
    want = dict.fromkeys(cap, 0.0)

    def take(weights: dict[str, float], amount: float) -> float:
        """Distribute `amount` by `weights`, respecting caps; returns what could not be placed."""
        left = amount
        while left > 1e-9:
            live = {s: v for s, v in weights.items() if v > 1e-12 and cap[s] - want[s] > 1e-9}
            if not live:
                break
            pool = sum(live.values())
            placed = 0.0
            for s, v in live.items():
                add = min(left * v / pool, cap[s] - want[s])
                want[s] += add
                placed += add
            if placed <= 1e-9:
                break
            left -= placed
        return left

    dropped = {s: h * p for s, h, _, p, w in rows if w <= 0}
    left = take(dropped, min(sum(dropped.values()), target))
    left += target - min(sum(dropped.values()), target)
    excess = {s: max(h * p - remaining * w / 100.0, 0.0) for s, h, _, p, w in rows if w > 0}
    total_excess = sum(excess.values())
    if left > 1e-9 and total_excess > 0:
        left = take(excess, min(left, total_excess)) + max(left - total_excess, 0.0)
    if left > 1e-9:
        take({s: h * p - want[s] for s, h, _, p, _ in rows}, left)

    price = {s: p for s, _, _, p, _ in rows}
    free = {s: f for s, _, f, _, _ in rows}
    qty = {s: min(int(want[s] / price[s] + 1e-9), free[s]) for s in want}
    short = target - sum(qty[s] * price[s] for s in qty)
    # Hand out leftover value one share at a time to whoever is closest to its next whole share
    for s in sorted(want, key=lambda x: (want[x] / price[x]) % 1.0, reverse=True):
        if want[s] > qty[s] * price[s] + 1e-9 and qty[s] < free[s] and short >= price[s] * 0.5:
            qty[s] += 1
            short -= price[s]
    if sum(qty.values()) == 0 and total_shares >= 3:
        movable = [s for s in want if want[s] > 0 and free[s] > 0]
        if movable:
            qty[max(movable, key=lambda x: want[x] / price[x])] = 1
    if total_shares > 1 and sum(qty.values()) >= total_shares:
        keep = min((s for s in qty if qty[s] > 0), key=lambda x: want[x] / price[x] - qty[x])
        qty[keep] -= 1  # a partial take-profit must never close the whole position
    return {s: q for s, q in qty.items() if q > 0}


# ---------- Live view of one ETF for one bot ----------


@dataclass
class ETFMarket:
    """Quotes + NAV snapshot used for one decision, so trigger check and order prices can never disagree."""

    etf: CustomETF
    session: MarketSessionInfo
    quotes: dict[str, Quote]
    prices: dict[str, float] = field(default_factory=dict)
    nav: float = 0.0
    nav_ok: bool = False
    nav_reason: str = ""


class CustomETFBotMixin:
    """Mixed into `StrategyEngine`; only touches bots with `custom_etf_id`."""

    # ---------- Loading & quoting ----------

    def _load_bot_etf(self, custom_etf_id: str) -> CustomETF:
        try:
            etf = self.db.get_custom_etf_checked(custom_etf_id)
        except CorruptRowError as cre:
            raise ValueError(f"自組 ETF {custom_etf_id} 帳本資料損毀，無法用於機器人") from cre
        if etf is None:
            raise ValueError("此帳號找不到指定的自組 ETF（自組 ETF 不可跨帳號使用），請先在目前帳號建立")
        if etf.broker_mode != self.broker.broker_type:
            raise ValueError(f"自組 ETF {etf.ticker} 屬於其他帳號，不可跨帳號建立機器人")
        return etf

    def _etf_bot_symbols(self, bot: BotConfig, etf: Optional[CustomETF]) -> list[str]:
        syms = {c.symbol for c in bot.etf_constituents if c.shares > 0}
        if etf is not None:
            syms |= {c.symbol for c in etf.constituents}
        elif not syms:
            syms = {c.symbol for c in bot.etf_constituents}
        return sorted(syms)

    def _bot_market_symbols(self, bot: BotConfig, etfs_by_id: dict[str, CustomETF]) -> set[str]:
        """Real tradable symbols behind a bot: what must be quoted and subscribed."""
        if not bot.custom_etf_id:
            return {bot.symbol}
        return set(self._etf_bot_symbols(bot, etfs_by_id.get(bot.custom_etf_id)))

    def _snapshot_etf_market(
        self,
        etf: CustomETF,
        bot: Optional[BotConfig] = None,
        *,
        quotes: Optional[dict[str, Quote]] = None,
    ) -> ETFMarket:
        session = self.get_market_session()
        syms = {c.symbol for c in etf.constituents}
        if bot is not None:
            syms |= {c.symbol for c in bot.etf_constituents if c.shares > 0}
        raw = {s: (quotes[s] if quotes and s in quotes else self.broker.get_quote(s)) for s in sorted(syms)}
        # Same rule as ordinary bots: outside regular hours the extended print is the live price
        eff: dict[str, Quote] = {}
        for s, q in raw.items():
            use_ext = not q.is_override and not session.is_rth and q.extended_price and q.extended_price > 0
            eff[s] = q.model_copy(update={"price": float(q.extended_price)}) if use_ext else q
        nav, _ret, held, missing, unverified = self._evaluate_etf_virtual_nav(etf, eff)
        if unverified and self.market_data.enable_live_yahoo:
            self.market_data.schedule_background_split_sync(
                unverified, self._effective_base_price_et_date(), need_quote_cache=True
            )
        reason = ""
        if unverified:
            reason = f"成分股 {'、'.join(sorted(set(unverified)))} 尚未完成拆合股驗證"
        elif missing:
            reason = f"成分股 {'、'.join(sorted(set(missing)))} 缺乏有效報價或基準價"
        elif held:
            reason = "合成淨值尚未通過驗證"
        prices = {s: float(q.price) for s, q in eff.items() if self._is_quote_usable_for_valuation(q)}
        return ETFMarket(
            etf=etf, session=session, quotes=eff, prices=prices, nav=float(nav), nav_ok=not held and nav > 0, nav_reason=reason
        )

    def _etf_market_blocker(self, mkt: ETFMarket, *, planning: bool = False, for_exit: bool = False) -> str:
        """Why the basket may not be priced/sent right now ('' = fine). Every current constituent must pass."""
        for c in mkt.etf.constituents:
            q = mkt.quotes[c.symbol]
            if planning:
                ok = self._is_quote_usable_for_offhours_planning(q)
            elif for_exit:
                # Wave 2 (A8): one halted constituent never freezes the healthy ones' exits / take-profits
                # (it is skipped at send time and refilled once it trades again)
                ok = q.is_halted or self._is_quote_exit_tradable(q, mkt.session)
            else:
                ok = self._is_quote_tradable(q, require_rth_ready=mkt.session.is_rth)
            if ok:
                continue
            if q.is_halted:
                return f"成分股 {c.symbol} 暫停交易"
            if mkt.session.is_rth and not q.rth_session_ready:
                return f"成分股 {c.symbol} 尚未收到今日{'盤中' if self.market == 'TW' else '正規盤'}有效開盤報價"
            if q.is_stale:
                return f"成分股 {c.symbol} 即時報價已逾時"
            return f"成分股 {c.symbol} 尚無有效即時報價"
        return "" if mkt.nav_ok else (mkt.nav_reason or "合成淨值尚未通過驗證")

    def _cached_etf_market(self, bot: BotConfig) -> Optional[tuple[CustomETF, dict[str, float], float]]:
        """(etf, prices, nav) from caches only; safe inside a DB transaction. None when not fully known."""
        try:
            etf = self.db.get_custom_etf(bot.custom_etf_id or "")
            if etf is None:
                return None
            quotes: dict[str, Quote] = {}
            for s in self._etf_bot_symbols(bot, etf):
                q = self.broker.get_cached_quote_with_age(s)[0]
                if not self._is_quote_usable_for_valuation(q):
                    return None
                quotes[s] = q
            nav, _r, held, _m, _u = self._evaluate_etf_virtual_nav(etf, quotes)
            return None if (held or nav <= 0) else (etf, {s: float(q.price) for s, q in quotes.items()}, float(nav))
        except Exception:
            logger.exception("Cached NAV unavailable for ETF bot %s", bot.id)
            return None

    @staticmethod
    def _etf_bot_value(bot: BotConfig, prices: dict[str, float]) -> float:
        """Market value of the bot's own shares; a constituent without any usable price counts at cost."""
        return round(
            sum(
                c.shares * prices[c.symbol] if prices.get(c.symbol, 0.0) > 0 else c.total_cost_basis
                for c in bot.etf_constituents
                if c.shares > 0
            ),
            2,
        )

    def _etf_52w_high(self, etf: CustomETF) -> tuple[float, bool]:
        """Synthetic 52-week NAV high and whether it comes from complete, real daily bars."""
        try:
            res = self.get_custom_etf_kbars(etf.id, 365) or {}
        except Exception:
            logger.exception("Synthetic 52W high unavailable for %s", etf.ticker)
            return 0.0, False
        complete = (
            bool(res.get("uses_base_prices"))
            and not (res.get("missing_symbols") or [])
            and float(res.get("coverage_weight_pct") or 0.0) >= 99.9
        )
        high = float(res.get("high_52w") or 0.0) if complete else 0.0
        return high, high > 0 and res.get("data_source") not in ("simulated", "unavailable")

    # ---------- Planning (A1: every batch must buy at least 1 share of every constituent) ----------

    def _etf_min_fee(self, settings: AppSettings) -> float:
        return max(float(settings.tw_odd_lot_min_fee_twd), 0.0) if self.market == "TW" else 0.01

    def _etf_leg_specs(
        self, constituents: Iterable[CustomETFConstituent], prices: dict[str, float], slippage_pct: float, scale: float = 1.0
    ) -> list[LegSpec]:
        rows = [c for c in constituents if c.target_weight_pct > 0]
        total_w = sum(c.target_weight_pct for c in rows) or 100.0
        return [
            LegSpec(
                symbol=c.symbol,
                name_zh=c.name_zh,
                weight=c.target_weight_pct / total_w,
                price=prices.get(c.symbol, 0.0) * scale,
                limit_price=self._round_market_price(
                    prices.get(c.symbol, 0.0) * scale * (1.0 + slippage_pct / 100.0), c.symbol, "up", clamp_limits=False
                ),
            )
            for c in rows
        ]

    def _plan_etf_tranches(
        self,
        constituents: list[CustomETFConstituent],
        prices: dict[str, float],
        nav: float,
        *,
        budget: float,
        weights: list[float],
        drops: list[float],
        anchor_mode: str,
        reference_high: float,
        slippage_pct: float,
        t1_anchor: Optional[float] = None,
        skip_indexes: frozenset[int] = frozenset(),
    ) -> tuple[list[TrancheState], list[dict[str, Any]], float]:
        """Return (tranches with per-constituent estimates, legs that cannot buy 1 share, minimum total budget)."""
        settings = self.db.get_settings()
        fee_rate, min_fee = self._effective_buy_fee_rate(settings), self._etf_min_fee(settings)
        tranches = compute_tranche_plan(
            budget_usd=budget,
            tranche_weights=weights,
            buy_drops_pct=drops,
            anchor_mode=anchor_mode,  # type: ignore[arg-type]
            reference_high=reference_high,
            current_price=nav,
            t1_anchor_price=t1_anchor,
            fee_rate=fee_rate,
        )
        shortfalls: list[dict[str, Any]] = []
        min_budget = 0.0
        for tr in tranches:
            if tr.index in skip_indexes:
                continue
            if tr.weight_pct <= 0:
                tr.planned_shares = 0  # a batch the user switched off
                continue
            # A batch whose line is already above the market is bought at today's prices
            specs = self._etf_leg_specs(constituents, prices, slippage_pct, min(tr.trigger_price / nav, 1.0) if nav > 0 else 1.0)
            tr.etf_legs = plan_basket_buy(
                tr.allocated_usd, specs, fee_rate, min_fee, tw_settings=settings if self.market == "TW" else None,
            )
            tr.planned_shares = sum(l.planned_shares for l in tr.etf_legs)
            for s, l in zip(specs, tr.etf_legs):
                one = _leg_reserve(s, 1, fee_rate, min_fee, settings if self.market == "TW" else None)
                min_budget = max(min_budget, one / (s.weight * tr.weight_pct / 100.0))
                if l.planned_shares < 1:
                    shortfalls.append(
                        {
                            "tranche_index": tr.index,
                            "symbol": s.symbol,
                            "name_zh": s.name_zh,
                            "leg_budget_usd": round(tr.allocated_usd * s.weight, 2),
                            "est_price": round(s.price, 2),
                            "one_share_cost_usd": one,
                        }
                    )
        return tranches, shortfalls, round_up_budget(min_budget, self.currency) if min_budget > 0 else 0.0

    def _etf_budget_error(self, ticker: str, shortfalls: list[dict[str, Any]], min_budget: float) -> str:
        cur = self._cur()
        listed = "；".join(
            f"第 {s['tranche_index']} 批 {s['symbol']} 分配 {cur}{s['leg_budget_usd']:,.2f}，買 1 股約需 {cur}{s['one_share_cost_usd']:,.2f}"
            for s in shortfalls[:4]
        )
        more = f"；另有 {len(shortfalls) - 4} 項" if len(shortfalls) > 4 else ""
        return (
            f"預算不足：自組 ETF {ticker} 每一批的每檔成分股都必須至少買得到 1 股（{listed}{more}）。"
            f"建議最低總預算 {cur}{min_budget:,.0f}"
        )

    def _etf_reference_high(self, etf: CustomETF, mkt: ETFMarket, requested: Optional[float]) -> float:
        if requested and requested > 0:
            return max(requested, mkt.nav)
        high, is_live = self._etf_52w_high(etf)
        if not self._is_paper_broker() and not is_live:
            raise ValueError(f"無法取得自組 ETF {etf.ticker} 完整的真實合成 52 週高點，{self._strict_acct_zh()}禁止使用靜態備援高點")
        return max(high, mkt.nav)

    def _preview_etf_bot(self, req: PreviewBotRequest) -> dict[str, Any]:
        etf = self._load_bot_etf(req.custom_etf_id or "")
        self._prefetch_etf_quotes(etf)
        mkt = self._snapshot_etf_market(etf)
        if not mkt.nav_ok:
            raise ValueError(f"自組 ETF {etf.ticker} 目前無法試算：{mkt.nav_reason}")
        ref_high = self._etf_reference_high(etf, mkt, req.reference_high)
        nav = req.current_price if (req.current_price and req.current_price > 0) else mkt.nav
        scale = nav / mkt.nav
        tranches, shortfalls, min_budget = self._plan_etf_tranches(
            etf.constituents,
            {s: p * scale for s, p in mkt.prices.items()},
            nav,
            budget=req.budget_usd,
            weights=req.tranche_weights,
            drops=req.buy_drops_pct,
            anchor_mode=req.anchor_mode,
            reference_high=ref_high,
            slippage_pct=req.slippage_limit_pct,
        )
        fee_rate = self._effective_buy_fee_rate(self.db.get_settings())

        def gross(t: TrancheState) -> float:
            return sum(l.planned_shares * l.est_price for l in t.etf_legs)

        deployed = round(sum(gross(t) for t in tranches), 2)
        units = sum(gross(t) / min(t.trigger_price, nav) for t in tranches if t.trigger_price > 0)
        blended = round(deployed / units, 2) if units > 0 else 0.0
        fees = round(deployed * fee_rate, 2)
        total = sum(t.planned_shares for t in tranches)
        candidates = tranches[:1] if req.anchor_mode == "deep_dip" else tranches
        immediate = [t for t in candidates if t.planned_shares > 0 and nav <= t.trigger_price]

        def tiers(shares: int, avg: float) -> list[dict[str, Any]]:
            return [
                t.model_dump()
                for t in self._label_etf_tiers(compute_tp_tiers(shares, avg, req.tp1_pct, req.tp2_pct, req.trailing_stop_pct))
            ]

        return {
            "is_custom_etf": True,
            "custom_etf_id": etf.id,
            "etf_ticker": etf.ticker,
            "etf_name": etf.name,
            "budget_sufficient": not shortfalls,
            "min_budget_usd": min_budget,
            "budget_shortfalls": shortfalls,
            "immediate_tranches": [t.index for t in immediate],
            "immediate_cost_usd": round(sum(l.est_cost_usd for t in immediate for l in t.etf_legs), 2),
            "untradable_reason": self._etf_budget_error(etf.ticker, shortfalls, min_budget) if shortfalls else "",
            "current_price": round(nav, 2),
            "reference_high": round(max(ref_high, nav), 2),
            "tranches": [t.model_dump() for t in tranches],
            "total_planned_shares": total,
            "total_deployed_usd": deployed,
            "total_estimated_fee_usd": fees,
            "leftover_cash_usd": round(max(req.budget_usd - deployed - fees, 0.0), 2),
            "blended_avg_cost_all_filled": blended,
            "tp_preview_after_t1": tiers(tranches[0].planned_shares, tranches[0].trigger_price),
            "tp_preview_all_filled": tiers(total, blended),
        }

    def _prefetch_etf_quotes(self, etf: CustomETF) -> None:
        try:
            self.broker.prefetch_quotes([c.symbol for c in etf.constituents])
        except Exception:
            logger.warning("Quote prefetch failed for custom ETF %s; using per-symbol quotes", etf.ticker)

    # ---------- Lifecycle ----------

    def _create_etf_bot(self, req: CreateBotRequest, eff_idem: Optional[str]) -> BotConfig:
        etf = self._load_bot_etf(req.custom_etf_id or "")
        self._prefetch_etf_quotes(etf)
        # Quotes and history are fetched before taking the engine lock, same as ordinary bots
        mkt = self._snapshot_etf_market(etf)
        ref_error: Optional[ValueError] = None
        ref_high = mkt.nav
        try:
            ref_high = self._etf_reference_high(etf, mkt, req.reference_high)
        except ValueError as exc:
            ref_error = exc
        with self._mutation_lock("create_bot"):
            if eff_idem:
                cached = self.db.get_idempotency_result(eff_idem)
                if cached and cached.get("kind") == "bot" and cached.get("bot_id"):
                    existing = self.db.get_bot(str(cached["bot_id"]))
                    if existing is not None:
                        return existing
            etf = self._load_bot_etf(etf.id)  # weights may have been edited while quotes were loading
            if {c.symbol for c in etf.constituents} != {c.symbol for c in mkt.etf.constituents}:
                raise ValueError(f"自組 ETF {etf.ticker} 成分股剛剛被修改，請重新試算後再建立機器人")
            mkt.etf = etf
            # Off-hours accepts genuine closing prices; regular hours need live ones. Placeholders and halts never pass.
            blocker = self._etf_market_blocker(mkt, planning=not mkt.session.is_rth)
            if blocker:
                raise ValueError(f"自組 ETF {etf.ticker} 目前無法建立機器人：{blocker}")
            if ref_error is not None:
                raise ref_error
            tranches, shortfalls, min_budget = self._plan_etf_tranches(
                etf.constituents,
                mkt.prices,
                mkt.nav,
                budget=req.budget_usd,
                weights=req.tranche_weights,
                drops=req.buy_drops_pct,
                anchor_mode=req.anchor_mode,
                reference_high=ref_high,
                slippage_pct=req.slippage_limit_pct,
            )
            if shortfalls:
                raise ValueError(self._etf_budget_error(etf.ticker, shortfalls, min_budget))
            if not any(t.planned_shares for t in tranches) or (
                req.anchor_mode == "deep_dip" and tranches[0].planned_shares <= 0
            ):
                raise ValueError("第 1 批資金權重不可為 0，深跌階梯須先成交第 1 批才會啟動後續批次")
            label = "寬網格" if req.strategy_type == "wide_grid" else "核心分批"
            bot = BotConfig(
                id=f"bot-{etf.ticker.lower()}-{uuid.uuid4().hex[:6]}",
                name=(req.name or "").strip() or f"{etf.ticker} {label} #{len(self.db.list_bots_safe()[0]) + 1}",
                symbol=etf.ticker,
                custom_etf_id=etf.id,
                etf_constituents=[self._blank_etf_row(c) for c in etf.constituents],
                strategy_type=req.strategy_type,
                execution_mode=req.execution_mode,
                anchor_mode=req.anchor_mode,
                broker_mode=self.broker.broker_type,
                budget_usd=round(req.budget_usd, 2),
                tranche_weights=req.tranche_weights,
                buy_drops_pct=req.buy_drops_pct,
                tp1_pct=req.tp1_pct,
                tp2_pct=req.tp2_pct,
                trailing_stop_pct=req.trailing_stop_pct,
                skim_ratio_pct=req.skim_ratio_pct,
                slippage_limit_pct=req.slippage_limit_pct,
                reference_high=round(ref_high, 2),
                tranches=tranches,
                idempotency_key=eff_idem,
            )
            self._rebuild_etf_tiers(bot, reset=True)
            check_mutation_cancelled("create_bot_commit")
            with self.db.atomic():
                self.db.save_bot(bot)
                if eff_idem:
                    self.db.save_idempotency_result(eff_idem, {"kind": "bot", "bot_id": bot.id})
            self._emit("bot_created", bot.model_dump())
            if req.immediate_first_tranche and tranches[0].planned_shares > 0:
                try:
                    evs = self._fire_etf_tranche(bot, bot.tranches[0], mkt, "開單立即觸發第 1 批建倉", planned_offhours=True)
                    if evs:
                        self._push_notifications(evs)
                except MutationCancelledError:
                    logger.warning("create_bot immediate basket aborted by caller timeout; bot %s preserved", bot.id)
                bot = self.db.get_bot(bot.id) or bot
            return bot

    @staticmethod
    def _blank_etf_row(c: CustomETFConstituent) -> BotETFConstituent:
        return BotETFConstituent(symbol=c.symbol, name_zh=c.name_zh, role=c.role, target_weight_pct=c.target_weight_pct)

    def _plan_etf_bot_update(self, bot: BotConfig, req: UpdateBotRequest, mkt: ETFMarket) -> list[TrancheState]:
        """Recompute the not-yet-bought batches for an edited bot; raises before anything is changed."""
        if not mkt.nav_ok:
            raise ValueError(f"自組 ETF {bot.symbol} 目前無法重新試算：{mkt.nav_reason}")
        drops = (
            list(req.buy_drops_pct)
            if req.buy_drops_pct is not None and len(req.buy_drops_pct) == len(bot.tranche_weights)
            else bot.buy_drops_pct
        )
        tranches, shortfalls, min_budget = self._plan_etf_tranches(
            mkt.etf.constituents,
            mkt.prices,
            mkt.nav,
            budget=req.budget_usd or bot.budget_usd,
            weights=bot.tranche_weights,
            drops=drops,
            anchor_mode=req.anchor_mode or bot.anchor_mode,
            reference_high=req.reference_high or bot.reference_high,
            slippage_pct=req.slippage_limit_pct if req.slippage_limit_pct is not None else bot.slippage_limit_pct,
            t1_anchor=bot.t1_anchor_price,
            skip_indexes=frozenset(t.index for t in bot.tranches if t.status != "waiting" or t.etf_fired_date),
        )
        if shortfalls:
            raise ValueError(self._etf_budget_error(bot.symbol, shortfalls, min_budget))
        return tranches

    @staticmethod
    def _apply_etf_replan(bot: BotConfig, planned: list[TrancheState], *, allocations: bool) -> None:
        for old, new in zip(bot.tranches, planned):
            if old.status != "waiting" or old.etf_fired_date or any(l.halt_reason for l in old.etf_legs):
                continue
            old.trigger_price = new.trigger_price
            old.drop_pct = new.drop_pct
            if allocations:
                old.allocated_usd = new.allocated_usd
            if new.etf_legs or new.weight_pct <= 0:
                old.planned_shares = new.planned_shares
                old.etf_legs = new.etf_legs

    def _replan_unfired_etf_tranches(self, bot: BotConfig, etf: CustomETF, prices: dict[str, float], nav: float) -> None:
        planned, _short, _min = self._plan_etf_tranches(
            etf.constituents,
            prices,
            nav,
            budget=bot.budget_usd,
            weights=bot.tranche_weights,
            drops=bot.buy_drops_pct,
            anchor_mode=bot.anchor_mode,
            reference_high=bot.reference_high,
            slippage_pct=bot.slippage_limit_pct,
            t1_anchor=bot.t1_anchor_price,
        )
        self._apply_etf_replan(bot, planned, allocations=False)

    def _transfer_etf_bot_shares_to_manual(self, bot: BotConfig) -> None:
        for c in bot.etf_constituents:
            if c.shares <= 0:
                continue
            self._merge_into_manual(c, c.shares, bot_id=bot.id)

    # ---------- Protecting / syncing the ETF definition ----------

    def _bots_of_etf(self, etf_id: str) -> list[BotConfig]:
        return [b for b in self.db.list_bots_safe()[0] if b.custom_etf_id == etf_id]

    def _assert_etf_deletable(self, etf: CustomETF) -> None:
        blocking: list[str] = []
        for b in self._bots_of_etf(etf.id):
            why = []
            if not (b.is_paused or b.status == "paused"):
                why.append("運行中")
            if b.total_shares > 0:
                why.append(f"持有 {b.total_shares} 股成分股")
            orders, comps = self._etf_inflight(b.id)
            if orders or comps:
                why.append(f"{len(orders) + len(comps)} 筆未決委託或排隊單")
            if why:
                blocking.append(f"{b.name}（{'、'.join(why)}）")
        if any(str(r.get("symbol") or "").upper() == etf.ticker.upper() for r in self.db.list_bots_safe()[1]):
            blocking.append("一個帳本資料異常的機器人")
        if blocking:
            raise ValueError(
                f"自組 ETF {etf.ticker} 仍被機器人使用，禁止刪除：{'；'.join(blocking)}。請先賣出持倉並暫停或刪除對應機器人"
            )

    def _validate_etf_weights_for_bots(
        self, etf: CustomETF, new_rows: list[CustomETFConstituent], quotes: dict[str, Quote]
    ) -> None:
        """Reject a weight change that would leave a bot with a batch unable to buy 1 share of something."""
        bots = self._bots_of_etf(etf.id)
        if not bots:
            return
        prices = {s: float(q.price) for s, q in quotes.items() if self._is_quote_usable_for_valuation(q)}
        missing = [c.symbol for c in new_rows if prices.get(c.symbol, 0.0) <= 0]
        if missing:
            raise ValueError(f"成分股 {'、'.join(missing)} 缺乏有效報價，無法確認機器人每批是否買得到 1 股，請稍後再修改")
        nav, _r, _h, _m, _u = self._evaluate_etf_virtual_nav(etf, quotes)
        for b in bots:
            done = frozenset(t.index for t in b.tranches if t.status != "waiting" or t.etf_fired_date)
            _t, shortfalls, min_budget = self._plan_etf_tranches(
                new_rows,
                prices,
                nav,
                budget=b.budget_usd,
                weights=b.tranche_weights,
                drops=b.buy_drops_pct,
                anchor_mode=b.anchor_mode,
                reference_high=b.reference_high,
                slippage_pct=b.slippage_limit_pct,
                t1_anchor=b.t1_anchor_price,
                skip_indexes=done,
            )
            if shortfalls:
                raise ValueError(
                    f"新權重會使機器人「{b.name}」尚未買進的批次無效，請先提高該機器人預算或調整權重。"
                    + self._etf_budget_error(etf.ticker, shortfalls, min_budget)
                )

    def _sync_etf_definition_to_bots(self, etf: CustomETF, quotes: dict[str, Quote]) -> int:
        """Push new target weights to every bot of this ETF. Dropped constituents stay at 0% until sold."""
        current = {c.symbol: c for c in etf.constituents}
        bots = self._bots_of_etf(etf.id)
        for b in bots:
            for o in self._etf_inflight(b.id)[0]:
                if o.action == "BUY" and o.symbol not in current and o.status in ("submitted", "partially_filled"):
                    self._request_cancel_order(o, f"成分股 {o.symbol} 已移出自組 ETF {etf.ticker}，撤銷未成交買單")
            with self.db.atomic():
                bot = self.db.get_bot(b.id)
                if bot is None:
                    continue
                self._sync_etf_rows(bot, etf)
                dropped = {l.symbol for t in bot.tranches for l in t.etf_legs} - set(current)
                for c in self._etf_inflight(bot.id)[1]:
                    if c.action == "BUY" and c.symbol in dropped:
                        self._close_etf_comp(c, "cancelled_user", f"成分股 {c.symbol} 已移出自組 ETF，取消買進排隊")
                for t in bot.tranches:
                    for l in t.etf_legs if t.etf_fired_date else ():
                        if l.symbol in dropped:
                            l.planned_shares = l.filled_shares
                prices = {s: float(q.price) for s, q in quotes.items() if self._is_quote_usable_for_valuation(q)}
                if all(prices.get(s, 0.0) > 0 for s in current):
                    nav, _r, held, _m, _u = self._evaluate_etf_virtual_nav(etf, quotes)
                    if not held:
                        self._replan_unfired_etf_tranches(bot, etf, prices, nav)
                self._refresh_etf_basket_status(bot)
                self.db.save_bot(bot)
            self._emit("bot_updated", bot.model_dump())
        return len(bots)

    def _sync_etf_rows(self, bot: BotConfig, etf: CustomETF) -> None:
        current = {c.symbol: c for c in etf.constituents}
        busy = {o.symbol for o in self._etf_inflight(bot.id)[0]}
        rows: list[BotETFConstituent] = []
        mine = {c.symbol: c for c in bot.etf_constituents}
        for sym, c in current.items():
            row = mine.pop(sym, None) or self._blank_etf_row(c)
            row.target_weight_pct = c.target_weight_pct
            row.name_zh = c.name_zh or row.name_zh
            row.role = c.role or row.role
            rows.append(row)
        for sym, row in mine.items():
            if row.shares > 0 or sym in busy:
                row.target_weight_pct = 0.0
                rows.append(row)
        bot.etf_constituents = rows

    # ---------- Basket state, derived from orders and queue rows ----------

    def _etf_inflight(self, bot_id: str) -> tuple[list[OrderRecord], list[QueuedCompensationOrder]]:
        orders = [o for o in self.db.list_reserved_orders() if o.bot_id == bot_id]
        comps = [
            c
            for st in ("queued", "processing")
            for c in self.db.list_compensation_orders(status=st)
            if c.bot_id == bot_id and c.custom_etf_id
        ]
        return orders, comps

    @staticmethod
    def _etf_baskets(bot: BotConfig) -> list[tuple[LegType, int, BasketState]]:
        return [("tranche", t.index, t) for t in bot.tranches] + [("tp_tier", t.tier, t) for t in bot.tp_tiers]

    @classmethod
    def _find_etf_basket(cls, bot: BotConfig, leg_type: Optional[str], index: int) -> Optional[BasketState]:
        return next((b for k, i, b in cls._etf_baskets(bot) if k == leg_type and i == index), None)

    @staticmethod
    def _etf_missing(
        basket: BasketState,
        leg: ETFBasketLeg,
        orders: list[OrderRecord],
        comps: list[QueuedCompensationOrder],
        exclude_comp_id: str = "",
    ) -> int:
        mine = [o for o in orders if o.etf_basket_id == basket.etf_basket_id and o.symbol == leg.symbol]
        live = sum(max(o.quantity - o.filled_quantity, 0) for o in mine)
        queued = sum(
            c.quantity
            for c in comps
            if c.etf_basket_id == basket.etf_basket_id and c.symbol == leg.symbol and c.id != exclude_comp_id
        )
        return max(leg.planned_shares - leg.filled_shares - live - queued, 0)

    def _refresh_etf_basket_status(self, bot: BotConfig) -> None:
        """Set each fired basket's status from its real orders. Mutates `bot`; the caller saves."""
        orders, comps = self._etf_inflight(bot.id)
        for _kind, _idx, b in self._etf_baskets(bot):
            if not b.etf_basket_id or not b.etf_fired_date:
                continue
            b.filled_shares = max(b.filled_shares, sum(l.filled_shares for l in b.etf_legs))
            if b.status == "skipped" and not b.filled_shares:
                continue
            mine = [o for o in orders if o.etf_basket_id == b.etf_basket_id]
            if isinstance(b, TrancheState):
                for leg in b.etf_legs:
                    cap = self.db.get_kv(f"etf_gap_cap:{bot.id}:{b.etf_basket_id}:{leg.symbol}")
                    if cap is not None:
                        # Keep uncertain orders reserved until their actual fills are known.
                        pending = sum(max(o.quantity - o.filled_quantity, 0) for o in mine if o.symbol == leg.symbol)
                        leg.planned_shares = max(leg.filled_shares + pending, int(cap))
            b.planned_shares = max(sum(l.planned_shares for l in b.etf_legs), b.filled_shares)
            is_t3 = isinstance(b, TakeProfitTierState) and b.tier == 3
            idle = "armed" if (is_t3 and bot.trailing_armed) else "waiting"
            if any(o.status in ("unknown", "needs_review") for o in mine):
                b.status = "unknown"
            elif mine:
                b.status = "cancel_pending" if all(o.status == "cancel_pending" for o in mine) else "submitted"
            elif all(l.filled_shares >= l.planned_shares for l in b.etf_legs):
                if not b.filled_shares:
                    if isinstance(b, TrancheState):
                        b.status = "skipped"
                    else:
                        self._unfire_etf_basket(b)
                        b.status = idle
                elif is_t3 and bot.total_shares > 0:
                    self._unfire_etf_basket(b)  # shares that were locked or arrived late still need a working stop
                    b.status = idle
                    continue
                else:
                    b.status = "filled"
            elif any(c.etf_basket_id == b.etf_basket_id for c in comps):
                b.status = "submitted"
            else:
                b.status = idle
            b.staged_order_id = (mine[0].broker_order_id or mine[0].id) if mine else None
            b.staged_at = (b.staged_at or utc_now_iso()) if mine else None

    def _refresh_etf_bot(self, bot_id: Optional[str]) -> None:
        bot = self.db.get_bot(bot_id or "")
        if bot is not None:
            self._refresh_etf_basket_status(bot)
            self.db.save_bot(bot)

    @staticmethod
    def _label_etf_tiers(tiers: list[TakeProfitTierState]) -> list[TakeProfitTierState]:
        for t in tiers:
            if t.tier in (1, 2):
                t.label = f"第 {t.tier} 階停利再平衡 (+{t.target_profit_pct:g}%)"
        return tiers

    def _rebuild_etf_tiers(self, bot: BotConfig, *, reset: bool = False) -> None:
        if bot.strategy_type != "wide_grid":
            return
        old = {} if reset else {t.tier: t for t in bot.tp_tiers}
        tiers = compute_tp_tiers(
            total_shares=bot.total_shares,
            avg_cost=bot.avg_cost,
            tp1_pct=bot.tp1_pct,
            tp2_pct=bot.tp2_pct,
            trailing_stop_pct=bot.trailing_stop_pct,
            trailing_high_price=bot.trailing_high_price,
            trailing_armed=bot.trailing_armed,
            existing_tiers=list(old.values()) or None,
        )
        for t in tiers:
            prev = old.get(t.tier)
            if prev is not None:
                t.etf_legs, t.etf_basket_id = prev.etf_legs, prev.etf_basket_id
                t.etf_fired_date, t.etf_fired_nav = prev.etf_fired_date, prev.etf_fired_nav
        bot.tp_tiers = self._label_etf_tiers(tiers)

    @staticmethod
    def _unfire_etf_basket(b: BasketState) -> None:
        b.etf_basket_id = b.etf_fired_date = b.etf_fired_nav = None
        b.staged_order_id = b.staged_at = None
        for l in b.etf_legs:
            l.filled_shares, l.filled_value_usd, l.attempts = 0, 0.0, 0
            l.user_hold_date = None
            if not l.halt_reason or l.halt_reason in _RESUMABLE_HALTS:
                l.last_error, l.halt_reason = "", ""

    def _halt_etf_baskets(self, bot_id: str, reason: str, action: Optional[str] = None) -> None:
        """Stop automatic refills after a non-transient interruption. They resume only if the NAV line is hit again."""
        bot = self.db.get_bot(bot_id)
        if bot is None or not bot.custom_etf_id:
            return
        changed = False
        for kind, _i, b in self._etf_baskets(bot):
            if not b.etf_fired_date or (action and action != ("BUY" if kind == "tranche" else "SELL")):
                continue
            for l in b.etf_legs:
                if (l.filled_shares < l.planned_shares and l.halt_reason != reason
                        and (not l.halt_reason or l.halt_reason in _RESUMABLE_HALTS)):
                    l.halt_reason = reason
                    changed = True
        if changed:
            self._refresh_etf_basket_status(bot)
            self.db.save_bot(bot)

    def _cancel_etf_gap(self, item):
        """Retire only this outstanding gap. Already filled and working shares keep their target."""
        bot = self.db.get_bot_checked(item.bot_id)
        basket = self._find_etf_basket(bot, item.leg_type, item.leg_index) if bot else None
        if not basket or not item.etf_basket_id or basket.etf_basket_id != item.etf_basket_id:
            return
        leg = next((l for l in basket.etf_legs if l.symbol == item.symbol), None)
        if not leg:
            return
        orders, comps = self._etf_inflight(bot.id)
        # An unknown leg consumes today's reservation but may ultimately fill zero.
        # Persist the target after cancellation independently of that reservation.
        confirmed = [o for o in orders if o.status not in _UNCLEAR]
        retired = min(item.quantity, self._etf_missing(basket, leg, confirmed, comps, exclude_comp_id=item.id))
        if retired:
            key = f"etf_gap_cancelled:{bot.id}:{item.etf_basket_id}:{item.symbol}"
            self.db.set_kv(key, str(int(self.db.get_kv(key) or 0) + retired))
            self.db.set_kv(f"etf_gap_cap:{bot.id}:{item.etf_basket_id}:{item.symbol}", str(leg.planned_shares - retired))
            self._refresh_etf_basket_status(bot)
            self.db.save_bot(bot)

    def _hold_etf_leg_after_user_cancel(
        self, bot: BotConfig, leg_type: Optional[str], index: int, symbol: str, hold_date: str
    ) -> Optional[str]:
        """GridTrader cancel = do not re-send this constituent today. The rest of the basket carries on."""
        b = self._find_etf_basket(bot, leg_type, index)
        leg = next((l for l in b.etf_legs if l.symbol == symbol), None) if b is not None else None
        if leg is None or not hold_date:
            return None
        leg.user_hold_date = hold_date
        self.db.save_bot(bot)
        return hold_date

    def _record_etf_rejection(self, leg, action, message, category=None):
        category = category or classify_rejection(message)
        leg.attempts += 1
        leg.last_error = f"{reject_label_zh(category, self.market)}（{message or '券商拒單'}）"[:160]
        if action == "BUY":
            if category not in _RETRYABLE_REJECTS:
                leg.halt_reason = f"{_HALT_REJECT}，{leg.last_error}"
            elif leg.attempts >= MAX_GAP_RETRIES:
                leg.halt_reason = f"{_HALT_CAP}（{MAX_GAP_RETRIES} 次），{leg.last_error}"

    def _note_etf_leg_failure(self, order: OrderRecord, message: str) -> str:
        """Stop only the failed buy leg. Protective exits remain active."""
        bot = self.db.get_bot_checked(order.bot_id or "")
        b = self._find_etf_basket(bot, order.leg_type, order.leg_index) if bot else None
        if bot is None or b is None or b.etf_basket_id != order.etf_basket_id:
            return ""
        for leg in b.etf_legs:
            if leg.symbol == order.symbol:
                self._record_etf_rejection(leg, order.action, message, order.reject_category)
                self.db.save_bot(bot)
                return leg.halt_reason
        return ""

    # ---------- Settling fills ----------

    def _etf_bot_row(self, bot: BotConfig, symbol: str) -> BotETFConstituent:
        row = next((c for c in bot.etf_constituents if c.symbol == symbol), None)
        if row is None:
            row = BotETFConstituent(symbol=symbol, target_weight_pct=0.0)
            bot.etf_constituents.append(row)
        return row

    @staticmethod
    def _sum_etf_rows(bot: BotConfig) -> None:
        bot.total_shares = sum(c.shares for c in bot.etf_constituents)
        bot.total_cost_basis = round(sum(c.total_cost_basis for c in bot.etf_constituents), 2) if bot.total_shares else 0.0

    @staticmethod
    def _align_etf_avg_cost(bot: BotConfig, nav: float, market_value: float) -> None:
        """Express the real cost of the basket on the NAV scale, so `nav / avg_cost - 1` IS the basket's return."""
        if nav > 0 and market_value > 0 and bot.total_shares > 0 and bot.total_cost_basis > 0:
            bot.avg_cost = round(nav * bot.total_cost_basis / market_value, 4)

    def _apply_etf_bot_buy_fill(
        self,
        bot: BotConfig,
        tranche: Optional[TrancheState],
        delta_qty: int,
        fill_p: float,
        order: OrderRecord,
        is_complete: bool,
        delta_gross_usd: Optional[float],
        delta_fee_usd: Optional[float],
    ) -> dict[str, Any]:
        gross = cents(delta_gross_usd) if delta_gross_usd is not None else cents(allocate(fill_p, delta_qty))
        fee = round(
            float(delta_fee_usd)
            if delta_fee_usd is not None
            else self._calc_fees("BUY", delta_qty, fill_p, exclude_order_id=order.id, symbol=order.symbol).total_fees_usd,
            2,
        )
        net = round(gross + fee, 2)
        known = self._cached_etf_market(bot)
        same_cycle = order.cycle_count is None or order.cycle_count == bot.cycle_count
        own = tranche if (tranche is not None and same_cycle and tranche.etf_basket_id == order.etf_basket_id) else None
        nav = known[2] if known else ((own.etf_fired_nav if own else None) or bot.avg_cost or bot.reference_high)

        row = self._etf_bot_row(bot, order.symbol)
        row.pure_cost = cents(held_gross(row, row.shares), gross)
        row.avg_cost = ledger_number(row.pure_cost, 1, row.shares + delta_qty, 4)
        row.total_cost_basis = round(row.total_cost_basis + net, 2)
        row.fees_paid_usd = round(row.fees_paid_usd + fee, 2)
        row.shares += delta_qty
        prev_cost, prev_avg = bot.total_cost_basis, bot.avg_cost
        self._sum_etf_rows(bot)
        bot.fees_paid_usd = round(bot.fees_paid_usd + fee, 2)
        if known:
            self._align_etf_avg_cost(bot, nav, self._etf_bot_value(bot, known[1]))
        elif nav > 0:
            units = (prev_cost / prev_avg if prev_avg > 0 else 0.0) + net / nav
            bot.avg_cost = round(bot.total_cost_basis / units, 4)

        selling = any(t.tier == 3 and t.etf_fired_date for t in bot.tp_tiers)
        restart = bot.trailing_armed and not selling
        if restart:
            bot.trailing_armed = False
            bot.trailing_high_price = round(nav, 2)
        else:
            bot.trailing_high_price = max(bot.trailing_high_price, round(nav, 2))
        bot.status = "paused" if bot.is_paused else self._derive_active_bot_status(bot)

        if own is not None:
            for l in own.etf_legs:
                if l.symbol == order.symbol:
                    l.filled_shares += delta_qty
                    l.filled_value_usd = round(l.filled_value_usd + gross, 2)
                    l.last_error = ""
            own.filled_shares += delta_qty
            own.fill_price = round(own.etf_fired_nav or nav, 2)
            own.filled_at = utc_now_iso()
            if own.index == 1 and not bot.t1_anchor_price:
                bot.t1_anchor_price = own.fill_price
                if bot.anchor_mode == "deep_dip":
                    if known:
                        self._replan_unfired_etf_tranches(bot, known[0], known[1], nav)
                    else:
                        for t in bot.tranches[1:]:
                            if t.status == "waiting" and not t.etf_fired_date:
                                t.trigger_price = round(bot.t1_anchor_price * (1.0 - t.drop_pct / 100.0), 2)
        self._rebuild_etf_tiers(bot, reset=restart)
        self._refresh_etf_basket_status(bot)

        pools = self.db.get_pools()
        pools.broker_cash_usd = round(pools.broker_cash_usd - net, 2)
        self.db.save_pools(pools)
        self.db.save_bot(bot)
        if pools.broker_cash_usd < 0:
            ev = {
                "event": "cash_overdraft_alert",
                "broker_cash_usd": pools.broker_cash_usd,
                "order_id": order.id,
                "message": (
                    f"自組 ETF 機器人 {bot.name} 買進 {order.symbol} {delta_qty} 股後{self._pool_zh()}帳上現金為負數"
                    f" ({self._cur()}{pools.broker_cash_usd:,.2f})！已鎖定新買單，{self._overdraft_check_zh()}"
                ),
            }
            logger.critical(ev["message"])
            self._emit("cash_overdraft_alert", ev)
            self._push_notifications([ev])
        kind = "order_filled" if is_complete else "order_partial_filled"
        out = {"order": order.model_dump(), "bot": bot.model_dump(), "delta_qty": delta_qty}
        self._emit(kind, out)
        return {"event": kind, **out}

    def _etf_skim_delta(self, bot: BotConfig, order: OrderRecord, delta_realized: float, skimmed_pool: float) -> float:
        """Skim on the NET profit of the whole basket.

        Constituents settle one by one; skimming each winner while ignoring the losers sold in the same take-profit
        would move principal out of the trading account. A later loser therefore gives back what was over-skimmed.
        """
        sibs = [o for o in self.db.list_orders_by_etf_basket(order.etf_basket_id or "") if o.id != order.id] + [order]
        realized = sum(decimal_amount(o.booked_realized_profit_usd) for o in sibs) + decimal_amount(delta_realized)
        skimmed = sum(decimal_amount(o.booked_skimmed_profit_usd) for o in sibs)
        delta = cents(allocate(max(realized, 0), bot.skim_ratio_pct, 100), -skimmed)
        if delta < 0:
            delta = -round(min(-delta, max(bot.skimmed_profit_usd, 0.0), max(skimmed_pool, 0.0)), 2)
        return delta

    def _apply_etf_bot_sell_fill(
        self,
        bot: BotConfig,
        tier: Optional[TakeProfitTierState],
        delta_qty: int,
        fill_p: float,
        order: OrderRecord,
        is_complete: bool,
        delta_gross_usd: Optional[float],
        delta_fee_usd: Optional[float],
        sale_replay=None,
    ) -> dict[str, Any]:
        gross = cents(delta_gross_usd) if delta_gross_usd is not None else cents(allocate(fill_p, delta_qty))
        fee = round(
            float(delta_fee_usd)
            if delta_fee_usd is not None
            else self._calc_fees("SELL", delta_qty, fill_p, exclude_order_id=order.id, symbol=order.symbol).total_fees_usd,
            2,
        )
        now = utc_now_iso()
        known = self._cached_etf_market(bot)
        same_cycle = order.cycle_count is None or order.cycle_count == bot.cycle_count
        own = tier if (tier is not None and same_cycle and tier.etf_basket_id == order.etf_basket_id) else None
        nav = known[2] if known else ((own.etf_fired_nav if own else None) or bot.trailing_high_price or bot.avg_cost)
        row = self._etf_bot_row(bot, order.symbol)
        qty = min(delta_qty, row.shares)
        o_gross, o_fee = self.db.attribute_sale(order, delta_qty, qty, gross, fee)

        def ledger(label: str, shares: int, **kw: float) -> CashflowEntry:
            entry = CashflowEntry(
                id=f"cf-{uuid.uuid4().hex[:8]}",
                bot_id=bot.id,
                bot_name=bot.name,
                symbol=order.symbol,
                cycle_count=bot.cycle_count,
                tier_label=label,
                shares_sold=shares,
                avg_cost=sale_replay.sale_average if sale_replay else row.avg_cost,
                sell_price=fill_p,
                created_at=now,
                **kw,
            )
            self.db.save_ledger_entry(entry)
            return entry

        if qty < delta_qty:
            over = delta_qty - qty
            o_net = cents(o_gross, -o_fee)
            pools = self.db.get_pools()
            pools.broker_cash_usd = cents(pools.broker_cash_usd, o_net)
            self.db.save_pools(pools)
            entry = ledger(
                f"⚠️ 超額賣出補帳 ({over}股)", over, gross_proceeds_usd=o_gross, fee_usd=o_fee, realized_profit_usd=0.0,
                principal_returned_usd=o_net, profit_skimmed_usd=0.0, profit_compounded_usd=0.0,
            )
            alert = {
                "event": "sell_overfill_alert",
                "bot_id": bot.id,
                "symbol": order.symbol,
                "overfill_qty": over,
                "credited_cash_usd": o_net,
                "message": (
                    f"{bot.name} 賣出 {order.symbol} 成交 {delta_qty} 股，超出帳上持股 {qty} 股；"
                    f"賣出款 {self._cur()}{o_net:,.2f} 已入帳{self._pool_zh()}，{'請核對本機模擬持股！' if self._is_paper_broker() else '請立即核對券商庫存！'}"
                ),
            }
            logger.critical(alert["message"])
            self._emit("sell_overfill_alert", alert)
            self._push_notifications([alert])
            gross, fee = cents(gross, -o_gross), cents(fee, -o_fee)
            if qty <= 0:
                kind = "order_filled" if is_complete else "order_partial_filled"
                return {
                    "event": kind, "order": order.model_dump(), "bot": bot.model_dump(),
                    "ledger": entry.model_dump(), "delta_qty": delta_qty, "overfill_qty": over,
                }

        basis = (cents(sale_replay.sale_basis) if sale_replay else
                 cents(allocate(row.total_cost_basis, qty, row.shares) if row.total_cost_basis > 0 else allocate(row.avg_cost, qty)))
        net = round(gross - fee, 2)
        realized = round(net - basis, 2)
        pools = self.db.get_pools()
        skim = self._etf_skim_delta(bot, order, realized, pools.skimmed_cash_pool_usd)
        principal = basis if realized > 0 else net
        label = tier.label if tier is not None else "手動賣出"
        entry = ledger(
            f"{label} · {order.symbol}" + ("（部分成交）" if not is_complete else ""),
            qty,
            gross_proceeds_usd=gross,
            fee_usd=fee,
            realized_profit_usd=realized,
            principal_returned_usd=principal,
            profit_skimmed_usd=skim,
            profit_compounded_usd=round(net - principal - skim, 2),
        )
        pools.broker_cash_usd = round(pools.broker_cash_usd + net - skim, 2)
        pools.skimmed_cash_pool_usd = round(pools.skimmed_cash_pool_usd + skim, 2)
        self.db.save_pools(pools)
        order.booked_realized_profit_usd = round(order.booked_realized_profit_usd + realized, 2)
        order.booked_skimmed_profit_usd = round(order.booked_skimmed_profit_usd + skim, 2)
        self.db.save_order(order)

        if sale_replay:
            sale_replay.apply_remaining(row)
        else:
            row.pure_cost = gross_after_sale(row, row.shares, qty)
            row.total_cost_basis = round(max(row.total_cost_basis - basis, 0.0), 2) if row.shares > qty else 0.0
        row.shares -= qty
        row.avg_cost = row.avg_cost if row.shares else 0.0
        row.realized_pnl_usd = round(row.realized_pnl_usd + realized, 2)
        row.fees_paid_usd = round(row.fees_paid_usd + fee, 2)
        self._sum_etf_rows(bot)
        bot.realized_profit_usd = round(bot.realized_profit_usd + realized, 2)
        bot.skimmed_profit_usd = round(bot.skimmed_profit_usd + skim, 2)
        bot.fees_paid_usd = round(bot.fees_paid_usd + fee, 2)
        if known:
            self._align_etf_avg_cost(bot, nav, self._etf_bot_value(bot, known[1]))
        if own is not None:
            for l in own.etf_legs:
                if l.symbol == order.symbol:
                    l.filled_shares += qty
                    l.filled_value_usd = round(l.filled_value_usd + gross, 2)
                    l.last_error = ""
            own.filled_shares += qty
            own.fill_price = round(nav, 2)
            own.filled_at = now

        prev_cycle = bot.cycle_count
        reassigned = sale_replay.next_cycle_orders if sale_replay else ()
        if reassigned and any(self.db.get_kv("unverified_fill_time:" + oid) for oid in (order.id, *reassigned)):
            raise InconsistentFill("整籃清倉或後續買進缺少券商成交時間，無法確認換輪順序。")
        reset = bool(reassigned) or (bot.total_shares == 0 and bot.auto_reset_cycle and bot.strategy_type == "wide_grid")
        if reset:
            # The later executions have already moved cash. Reassign whole orders within the
            # fill transaction and keep their per-symbol replayed basis, including buy fees.
            pending = set()
            for oid in reassigned:
                later = self.db.get_order_by_id(oid)
                if (not later or later.bot_id != bot.id or later.cycle_count not in (None, prev_cycle)
                        or later.tentative_fill_price or not self.db.booked_fills_match(later)):
                    raise InconsistentFill("新輪成交紀錄不完整，無法確認清倉換輪。")
                if (later.status not in ("filled", "cancelled", "expired", "rejected")
                        and later.filled_quantity < later.quantity):
                    pending.add(oid)
                later.cycle_count = prev_cycle + 1
                self.db.save_order(later)
            if pending:
                self._remember_cycle_cancels(bot.id, pending)
            self._start_next_etf_cycle(bot, known, nav)
            if reassigned:
                self._sum_etf_rows(bot)
                bot.avg_cost = nav
                bot.trailing_high_price = round(nav, 2)
                if known:
                    self._align_etf_avg_cost(bot, nav, self._etf_bot_value(bot, known[1]))
                self._rebuild_etf_tiers(bot, reset=True)
                bot.status = "paused" if bot.is_paused else self._derive_active_bot_status(bot)
            self.db.cancel_compensation_orders_for_bot(bot.id, f"第 {prev_cycle} 輪已清倉換輪，自動取消舊輪排隊補償單")
        else:
            self._refresh_etf_basket_status(bot)
            self._maybe_arm_etf_trailing(bot, nav)
            self._rebuild_etf_tiers(bot)
            self._refresh_etf_basket_status(bot)
            bot.status = "paused" if bot.is_paused else self._derive_active_bot_status(bot)
        self.db.save_bot(bot)
        kind = "order_filled" if is_complete else "order_partial_filled"
        out = {"order": order.model_dump(), "bot": bot.model_dump(), "ledger": entry.model_dump(), "delta_qty": delta_qty}
        self._emit(kind, out)
        return {
            "event": kind,
            **out,
            "_cycle_reset_bot_id": bot.id if reset else None,
            "_prev_cycle_count": prev_cycle if reset else None,
        }

    @staticmethod
    def _maybe_arm_etf_trailing(bot: BotConfig, nav: float) -> bool:
        if bot.strategy_type != "wide_grid" or bot.total_shares <= 0 or bot.trailing_armed or len(bot.tp_tiers) < 3:
            return False
        if any(t.status != "filled" for t in bot.tp_tiers[:2]):
            return False
        bot.trailing_armed = True
        bot.trailing_high_price = max(bot.trailing_high_price, round(nav, 2))
        bot.tp_tiers[2].status = "armed"
        bot.tp_tiers[2].target_price = round(bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2)
        if not bot.is_paused:
            bot.status = "trailing"
        return True

    def _start_next_etf_cycle(
        self, bot: BotConfig, known: Optional[tuple[CustomETF, dict[str, float], float]], exit_nav: float
    ) -> None:
        bot.cycle_count += 1
        bot.avg_cost = bot.total_cost_basis = bot.trailing_high_price = 0.0
        bot.t1_anchor_price = None
        bot.trailing_armed = False
        bot.reference_high = round(exit_nav, 2)
        if bot.anchor_mode == "deep_dip" and bot.buy_drops_pct and bot.buy_drops_pct[0] <= 0.0:
            # Same rule as ordinary bots: do not re-buy at the exit price, wait for a fresh dip
            bot.anchor_mode = "swing_high"
            curve = [6.0, 13.0, 21.0][: len(bot.tranche_weights)]
            while len(curve) < len(bot.tranche_weights):
                curve.append(round(min(curve[-1] + 7.0, 90.0), 1))
            bot.buy_drops_pct = curve
        bot.tranches = compute_tranche_plan(
            budget_usd=bot.budget_usd,
            tranche_weights=bot.tranche_weights,
            buy_drops_pct=bot.buy_drops_pct,
            anchor_mode=bot.anchor_mode,
            reference_high=bot.reference_high,
            current_price=exit_nav,
        )
        if known:
            self._sync_etf_rows(bot, known[0])
            self._replan_unfired_etf_tranches(bot, known[0], known[1], known[2])
        self._rebuild_etf_tiers(bot, reset=True)
        bot.status = "paused" if bot.is_paused else "monitoring"

    def _refresh_corrected_etf_cost(self, bot: BotConfig, old_basis: float, fee_only: bool) -> None:
        """Rebuild basket totals after the corrected constituent's remaining basis changes."""
        self._sum_etf_rows(bot)
        if not fee_only and old_basis > 0:
            bot.avg_cost = ledger_number(bot.avg_cost, bot.total_cost_basis, old_basis, 4)
        self._rebuild_etf_tiers(bot)
        self._refresh_etf_basket_status(bot)

    # ---------- Sending orders ----------

    def _free_etf_bot_shares(self, bot: BotConfig, symbol: str, exclude_comp_id: str = "") -> int:
        row = next((c for c in bot.etf_constituents if c.symbol == symbol), None)
        if row is None or row.shares <= 0:
            return 0
        orders, comps = self._etf_inflight(bot.id)
        locked = sum(
            max(o.quantity - o.filled_quantity, 0) for o in orders if o.symbol == symbol and o.action == "SELL"
        ) + sum(c.quantity for c in comps if c.symbol == symbol and c.action == "SELL" and c.id != exclude_comp_id)
        if self.market == "TW":
            # Wave 2 (A3): constituent shares bought today are T+0 locked until the next trading day
            free = max(row.shares - locked - self._t0_locked(bot_id=bot.id, symbol=symbol), 0)
            return self._t1_cap(free, symbol)
        return max(row.shares - locked, 0)

    def _split_etf_order(self, action: str, qty: int, limit_price: float, symbol: str, *, fast_exit: bool) -> list[int]:
        """Atomic exchange orders for one constituent (Taiwan: minimum-cost common / odd lot split)."""
        if self.market != "TW":
            return [qty]
        if fast_exit:
            chunks, whole = [], (qty // 1000) * 1000
            while whole > 0:
                chunks.append(min(whole, TW_MAX_COMMON_SHARES_PER_ORDER))
                whole -= chunks[-1]
            return chunks + ([qty % 1000] if qty % 1000 else [])
        return [int(l["quantity"]) for l in self._optimize_tw_legs(action, qty, limit_price, symbol).get("legs") or []]

    def _execute_etf_bot_leg(
        self,
        bot: BotConfig,
        *,
        leg_type: LegType,
        leg_index: int,
        basket_id: str,
        symbol: str,
        action: Literal["BUY", "SELL"],
        quantity: int,
        ref_price: float,
        note: str,
        comp_id: Optional[str] = None,
        exclude_comp_ids: Optional[set[str]] = None,
        idempotency_key: Optional[str] = None,
        quiet_reject: bool = False,
        price_bound: Optional[float] = None,
    ) -> dict[str, Any]:
        """Send one constituent. `outcome`: ok / rejected / unknown / cash / kill / offline / disposition
        (nothing raised for those). `price_bound` = BUY cap / SELL floor: a gap rests AT it (Wave 2, never cancelled)."""
        is_stop = leg_type == "tp_tier" and leg_index == 3
        slip = max(bot.slippage_limit_pct, 0.5) if is_stop else bot.slippage_limit_pct
        sign = 1.0 if action == "BUY" else -1.0
        limit = self._round_market_price(
            ref_price * (1.0 + sign * slip / 100.0), symbol, "up" if action == "BUY" else "down", clamp_action=action
        )
        bound = None
        if price_bound and price_bound > 0 and not is_stop:
            bound = self._round_market_price(price_bound, symbol, "down" if action == "BUY" else "up", clamp_limits=False)
            limit = min(limit, bound) if action == "BUY" else max(limit, bound)
        res: dict[str, Any] = {
            "symbol": symbol, "action": action, "quantity": quantity, "limit_price": limit, "fill_price": None,
            "sent": 0, "filled": 0, "outcome": "ok", "status": "skipped", "message": "",
        }
        if self.is_kill_switch_active():
            return {**res, "outcome": "kill", "message": "帳號急停中"}
        offline = self._check_broker_healthy_for_order()
        if offline is not None:
            return {**res, "outcome": "offline", "message": str(offline.get("message") or "券商離線")}
        if action == "SELL":
            quantity = min(quantity, self._free_etf_bot_shares(bot, symbol, exclude_comp_id=comp_id or ""))
        if quantity <= 0:
            return {**res, "quantity": 0, "outcome": "ok", "message": "無可賣股數" if action == "SELL" else "股數為 0"}
        if action == "BUY" and self._disposition_blocks_buy(symbol, quantity):
            return {**res, "outcome": "disposition", "message": f"{symbol} 為需預收款之處置股，暫停買進（意圖保留）"}
        if action == "SELL" and self.market == "TW":
            disp_ok, disp_msg = self._ensure_disposition_sell_reserve(symbol, quantity)
            if not disp_ok:
                return {**res, "outcome": "disposition", "message": f"{symbol} 處置股預收券失敗：{disp_msg}"}
        tif = self._default_tif()
        chunks = self._split_etf_order(action, quantity, limit, symbol, fast_exit=is_stop)
        base_limit = limit
        sub_legs = []
        res["sub_legs"] = sub_legs

        def record_chunk(outcome, message="", row=None):
            status = row.status if row else "skipped"
            sent_qty = dispatched_quantity(row) if row else 0
            filled = row.filled_quantity if row else 0
            price = row.fill_price if row else None
            sub_legs.append(dict(symbol=symbol, action=action, quantity=qty, limit_price=limit,
                                 fill_price=price, sent=sent_qty, filled=filled, outcome=outcome,
                                 status=status, message=message))
            res["sent"] += sent_qty
            res["filled"] += filled
            res.update(outcome=outcome, message=message)
            if price:
                res["fill_price"] = price
            if res["status"] != "submitted" or status in _UNCLEAR:
                res["status"] = status
            return res

        for i, qty in enumerate(chunks):
            lot: Any = ("IntradayOdd" if qty < 1000 else "Common") if self.market == "TW" else None
            # P0-6: odd-lot chunks priced from the separate odd-lot book (protected cap / floor)
            limit = (
                self._tw_odd_lot_adjusted_limit(action, qty, symbol, base_limit, ref_price)
                if (self.market == "TW" and qty < 1000)
                else base_limit
            )
            if bound is not None:
                limit = min(limit, bound) if action == "BUY" else max(limit, bound)
            res["limit_price"] = limit
            est = self._calc_fees(action, qty, limit, symbol=symbol, tif=tif, actual_order_lot=lot)
            session = self.get_market_session()
            now = utc_now_iso()
            check_mutation_cancelled("etf_bot_leg_pre_save")
            order = OrderRecord(
                id=f"ord-{uuid.uuid4().hex[:8]}",
                broker_order_id="",
                broker_type=self.broker.broker_type,
                bot_id=bot.id,
                bot_name=bot.name,
                leg_type=leg_type,
                leg_index=leg_index,
                cycle_count=bot.cycle_count,
                etf_basket_id=basket_id,
                custom_etf_id=bot.custom_etf_id,
                comp_id=comp_id,
                idempotency_key=f"{idempotency_key}|{i}" if idempotency_key else None,
                symbol=symbol,
                action=action,
                tif=tif,
                quantity=qty,
                limit_price=limit,
                notional_usd=est.gross_order_value_usd,
                fee_usd=est.total_fees_usd,
                status="pending_submit",
                submitted_et_date=session.et_date_str,
                effective_et_date=self._effective_order_date_for_session(session),
                note=note + (f"（拆單 {i + 1}/{len(chunks)}）" if len(chunks) > 1 else ""),
                created_at=now,
                updated_at=now,
            )
            with self.db.atomic():
                if comp_id:
                    current = self.db.get_compensation_order(comp_id)
                    if not current or current.status == "cancelled_user" or self.db.cancel_comp_if_marked(current):
                        return record_chunk("cancelled_user", "使用者已取消補償單")
                self.db.save_order(order)
            try:
                sent = self._submit_order(
                    BrokerOrderRequest(
                        symbol=symbol, action=action, quantity=qty, limit_price=limit, order_type="LMT", tif=tif
                    ),
                    order_id=order.id,
                    exclude_comp_id=comp_id,
                    exclude_comp_ids=exclude_comp_ids,
                )
                evidence.record_placement(self.db, order, sent)
            except _KillSwitchBlockedOrder as exc:
                self._rollback_unsent_order(order.id)
                return record_chunk("kill", str(exc))
            except _InsufficientFundsBlockedOrder as exc:
                self._rollback_unsent_order(order.id)
                return record_chunk("cash", str(exc))
            except MutationCancelledError:
                self._rollback_unsent_order(order.id)
                raise
            bid = (sent.broker_order_id or "").strip()
            order.updated_at = utc_now_iso()
            order.note = f"{order.note} | {sent.message}"
            if sent.status == "unknown" or (sent.status in ("submitted", "filled") and not bid):
                # May or may not be live at the exchange: lock it for review and never re-send this constituent
                order.status, order.broker_order_id = "needs_review", bid
                self.db.save_order(order)
                ev = {
                    "event": "order_unknown",
                    "order": order.model_dump(),
                    "reason": f"自組 ETF 機器人 {bot.name} 的 {symbol} 委託結果不明，已鎖定待核對且不會自動重送（{sent.message or '無回應'}）",
                }
                self._emit("order_unknown", ev)
                self._push_notifications([ev])
                return record_chunk("unknown", ev["reason"], order)
            if sent.status == "rejected":
                order.status, order.broker_order_id = "rejected", bid or f"REJ-{uuid.uuid4().hex[:6]}"
                order.reject_category = classify_rejection(sent.message, sent.error_code)
                res["reject_category"] = order.reject_category
                with self.db.atomic():
                    self.db.save_order(order)
                    self._note_etf_leg_failure(order, sent.message)
                ev = {"event": "order_rejected", "order": order.model_dump(), "message": sent.message}
                self._emit("order_rejected", ev)
                if not quiet_reject:
                    self._push_notifications([ev])
                return record_chunk("rejected", sent.message or "券商拒單", order)
            order.broker_order_id = bid
            if sent.initial_update is not None and self._initial_bot_outcome(order, sent):
                live = self.db.get_order_by_id(order.id) or order
                if live.status in _UNCLEAR:
                    return record_chunk("unknown", "委託尚待核對，請勿重複下單。", live)
                if live.status == "rejected":
                    return record_chunk("rejected", "券商已拒絕委託。", live)
                if live.status in ("cancelled", "expired"):
                    return record_chunk("cancelled", "券商已確認撤銷剩餘委託，請核對成交明細。", live)
                record_chunk("ok", row=live)
                continue
            if sent.status == "submitted":
                order.status = "submitted"
                self.db.save_order(order)
                self._emit("order_submitted", {"order": order.model_dump()})
                record_chunk("ok", row=order)
                continue
            px = sent.fill_price or limit
            fees = self._calc_fees(
                action, qty, px, exclude_order_id=order.id, symbol=symbol, tif=tif, actual_order_lot=lot
            )
            with self.db.atomic():
                order.status = "filled"
                order.filled_quantity = qty
                order.cum_filled_value_usd = ledger_number(px, qty, 1, 4)
                order.fill_price = px
                order.notional_usd = fees.gross_order_value_usd
                order.fee_usd = order.booked_fee_usd = fees.total_fees_usd
                self.db.save_order(order)
                self.db.require_new_order_fill(
                    order_id=order.id, broker_order_id=bid, symbol=symbol, action=action, delta_qty=qty,
                    cum_filled_qty=qty, fill_price=px, notional_usd=fees.gross_order_value_usd,
                    fee_usd=fees.total_fees_usd, created_at=order.updated_at,
                    time_verified=False,
                )
                fresh = self.db.get_bot_checked(bot.id) or bot
                basket = self._find_etf_basket(fresh, leg_type, leg_index)
                apply = self._apply_etf_bot_buy_fill if action == "BUY" else self._apply_etf_bot_sell_fill
                ev_fill = apply(fresh, basket, qty, px, order, True, fees.gross_order_value_usd, fees.total_fees_usd)
            record_chunk("ok", row=order)
            if ev_fill.get("_cycle_reset_bot_id"):
                self._cancel_old_cycle_open_orders(bot.id, int(ev_fill["_prev_cycle_count"]))
        return res

    def _send_etf_basket(
        self,
        bot: BotConfig,
        *,
        leg_type: LegType,
        leg_index: int,
        basket_id: str,
        action: Literal["BUY", "SELL"],
        qtys: dict[str, int],
        prices: dict[str, float],
        note: str,
        idempotency_key: Optional[str] = None,
    ) -> list[dict[str, Any]]:
        """Send every constituent once. One failure never blocks the others, except when the broker itself is unclear."""
        rows: list[dict[str, Any]] = []
        stop = ""
        for sym, qty in qtys.items():
            if stop:
                rows.append(
                    {"symbol": sym, "action": action, "quantity": qty, "limit_price": prices[sym], "fill_price": None,
                     "sent": 0, "filled": 0, "outcome": stop, "status": "deferred", "message": "券商狀態異常，暫緩送出"}
                )
                continue
            row = self._execute_etf_bot_leg(
                bot, leg_type=leg_type, leg_index=leg_index, basket_id=basket_id, symbol=sym, action=action, quantity=qty,
                ref_price=prices[sym], note=note, idempotency_key=f"{idempotency_key}|{sym}" if idempotency_key else None,
            )
            rows.append(row)
            if row["outcome"] in ("unknown", "offline"):
                stop = "deferred"
            elif row["outcome"] == "kill":
                stop = "kill"
        return rows

    def _record_etf_send(self, bot_id: str, leg_type: str, leg_index: int, rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
        """Write leg outcomes back, then queue same-day refills for transient failures."""
        bot = self.db.get_bot(bot_id)
        b = self._find_etf_basket(bot, leg_type, leg_index) if bot else None
        if bot is None or b is None or not b.etf_fired_date:
            return []
        by_sym = {r["symbol"]: r for r in rows}
        for l in b.etf_legs:
            r = by_sym.get(l.symbol)
            if r is None:
                continue
            # Rejections are already recorded with the individual order.
            if r["outcome"] in ("cash", "disposition"):
                # Wave 2 (A11/A4): a temporary cash shortfall / disposition hold only makes the leg WAIT; it keeps
                # being retried (backoff) until funds arrive / the disposition clears — never dropped.
                l.last_error = str(r["message"])[:160]
            elif r["outcome"] == "kill":
                l.halt_reason = _HALT_KILL
            elif r["outcome"] == "deferred":
                l.last_error = str(r["message"])[:160]
        self._refresh_etf_basket_status(bot)
        self.db.save_bot(bot)
        return self._queue_etf_gaps(bot_id)

    def _etf_basket_event(
        self, bot: BotConfig, action: str, reason: str, rows: list[dict[str, Any]], *, title: str, refills=(), emit=True
    ) -> dict[str, Any]:
        # The scheduler operates per symbol. User receipts describe each exchange order.
        rows = [leg for row in rows for leg in (row.get("sub_legs") or [row])]
        retrying = {c.symbol for c in refills}
        n = {k: sum(1 for r in rows if r["status"] == k) for k in ("filled", "submitted", "rejected", "cancelled")}
        n["submitted"] += sum(r["status"] in ("partially_filled", "cancel_pending") for r in rows)
        n["needs_review"] = sum(r["status"] in _UNCLEAR for r in rows)
        waiting = [f"{r['symbol']} {r['quantity']:,} 股" for r in rows if r["outcome"] in ("rejected", "deferred")]
        cash = [r["symbol"] for r in rows if r["outcome"] == "cash"]
        parts = [reason]
        if n["cancelled"]:
            parts.append(f"券商已確認撤銷 {n['cancelled']} 筆委託，請核對成交明細")
        if waiting:
            parts.append(f"{'、'.join(waiting)} 暫時未能送出")
        if cash:
            parts.append(f"{'、'.join(cash)} 因可用資金不足未送出")
        if n["needs_review"]:
            parts.append("含狀態不明委託，請核對券商 App，切勿重複下單")
        ev = {
            "event": "etf_bot_basket_sent",
            "etf_basket": True,
            "bot_id": bot.id,
            "bot_name": bot.name,
            "ticker": bot.symbol,
            "symbol": bot.symbol,
            "action": action,
            "title": title,
            "planned_count": len(rows),
            "filled_count": n["filled"],
            "submitted_count": n["submitted"],
            "unknown_count": n["needs_review"],
            "rejected_count": n["rejected"],
            "cancelled_count": n["cancelled"],
            "sent_quantity": sum(r["sent"] for r in rows),
            "filled_quantity": sum(r["filled"] for r in rows),
            "unknown": n["needs_review"] > 0,
            "partial_failure": any(r["outcome"] != "ok" for r in rows) and any(r["outcome"] == "ok" and r["sent"] for r in rows),
            "legs": [
                {**{k: r[k] for k in ("symbol", "action", "quantity", "limit_price", "fill_price", "status", "message")},
                 **({"retry_queued": True} if r["symbol"] in retrying and not r["sent"]
                    and r["status"] not in _UNCLEAR else {})}
                for r in rows
            ],
            "message": "；".join(p for p in parts if p),
        }
        if refills and action == "BUY":
            count, shares = len(refills), sum(c.quantity for c in refills)
            ev.update(queued=True, queued_comp_ids=[c.id for c in refills], queued_shares=shares)
        if refills and not ev["sent_quantity"] and not ev["unknown"] and action == "BUY":
            why = "".join(f"{r['symbol']}：{r['message']}。" for r in rows if r.get("message"))
            ev["message"] = (f"整籃暫未送出，已自動排入 {count} 筆補償續買（共 {shares} 股），"
                             f"券商恢復後將自動補單；如需中止可取消排隊補償單。{why}")
        elif refills and action == "BUY":
            ev["message"] += f"；剩餘 {shares:,} 股已排入自動補買"
        if emit:
            self._emit("etf_bot_basket_sent", ev)
        return ev

    # ---------- Firing baskets ----------

    def _etf_can_resume(self, b: BasketState, session: MarketSessionInfo) -> bool:
        """A basket interrupted earlier today may continue, but only because its NAV line is hit right now."""
        return bool(
            b.etf_fired_date
            and b.status in ("waiting", "armed")
            and any(l.halt_reason in _RESUMABLE_HALTS
                    and l.filled_shares < l.planned_shares and not self._etf_leg_held(l, session) for l in b.etf_legs)
        )

    @staticmethod
    def _etf_leg_held(l: ETFBasketLeg, session: MarketSessionInfo) -> bool:
        return bool(l.user_hold_date and session.et_date_str and session.et_date_str <= l.user_hold_date)

    def _bind_etf_basket_account(self, basket_id, *, resuming):
        """Bind a new live basket before its first order can reach the broker."""
        mode = self.db.active_mode
        if mode not in LIVE_ACCOUNT_IDS:
            return
        digest = evidence.account_digest(self._session_order_identity())
        key = "basket_acct:" + basket_id
        prior = self.db.get_kv(key)
        if not self.db.verify_live_account(mode, digest, allow_pin=False) or (prior and prior != digest):
            raise ValueError("無法確認此批次的下單帳戶，已停止送單。")
        if resuming and not prior:
            orders = self.db.list_orders_by_etf_basket(basket_id)
            if not orders or any(self.db.get_kv("order_acct:" + o.id) != digest for o in orders):
                raise ValueError("原批次缺少帳戶紀錄，請先核對原委託。")
        self.db.set_kv(key, digest)

    def _fire_etf_tranche(
        self, bot: BotConfig, tr: TrancheState, mkt: ETFMarket, reason: str, *, planned_offhours: bool = False,
        idempotency_key: Optional[str] = None, raise_on_cash: bool = False,
    ) -> list[dict[str, Any]]:
        if tr.status == "skipped" or (not tr.etf_fired_date and any(
                l.halt_reason and l.halt_reason not in _RESUMABLE_HALTS for l in tr.etf_legs)):
            return []
        if bot.anchor_mode == "deep_dip" and tr.index > 1 and not self._etf_first_tranche_filled(bot):
            return []
        settings = self.db.get_settings()
        if self.is_kill_switch_active(settings) or bot.is_paused or bot.status == "paused" or bot.buy_paused:
            return []
        must_queue = self._must_queue_for_rth(mkt.session)
        if self._etf_market_blocker(mkt, planning=planned_offhours and must_queue and not mkt.session.is_rth):
            return []
        if not must_queue and self._check_broker_healthy_for_order() is not None:
            return []
        orders, comps = self._etf_inflight(bot.id)
        if tr.etf_fired_date and (tr.filled_shares > 0 or any(
                self.db.get_kv(f"etf_gap_cancelled:{bot.id}:{tr.etf_basket_id}:{l.symbol}") for l in tr.etf_legs) or any(
                l.halt_reason and l.halt_reason not in _RESUMABLE_HALTS for l in tr.etf_legs)):
            qtys = {
                l.symbol: self._etf_missing(tr, l, orders, comps)
                for l in tr.etf_legs
                if l.halt_reason in _RESUMABLE_HALTS
                and not self._etf_leg_held(l, mkt.session)
            }
            new_legs = None
        else:
            held = {l.symbol: l.user_hold_date for l in tr.etf_legs if self._etf_leg_held(l, mkt.session)}
            fee_rate, min_fee = self._effective_buy_fee_rate(settings), self._etf_min_fee(settings)
            new_legs = plan_basket_buy(
                tr.allocated_usd,
                self._etf_leg_specs(mkt.etf.constituents, mkt.prices, bot.slippage_limit_pct),
                fee_rate,
                min_fee,
                keep_every_leg=True, tw_settings=settings if self.market == "TW" else None,
            )
            for l in new_legs:
                l.user_hold_date = held.get(l.symbol)
            qtys = {l.symbol: l.planned_shares for l in new_legs if l.symbol not in held}
        qtys = {s: q for s, q in qtys.items() if q > 0}
        if not qtys:
            return []
        need = round(
            sum(
                self._calc_fees(
                    "BUY", q, self._round_market_price(mkt.prices[s] * (1.0 + bot.slippage_limit_pct / 100.0), s, "up", clamp_action="BUY"), symbol=s
                ).buy_cash_reserve_net
                for s, q in qtys.items()
            ),
            2,
        )
        gate = self._evaluate_buy_cash_gate(need, symbol=bot.symbol, notify_on_block=True)
        if not gate["allowed"]:
            if raise_on_cash:
                raise ValueError(str(gate["reason"]))
            return []
        if new_legs is not None:
            tr.etf_legs = new_legs
            tr.etf_basket_id = f"ebb-{uuid.uuid4().hex[:10]}"
            tr.planned_shares = sum(l.planned_shares for l in new_legs)
            tr.filled_shares = 0
        tr.etf_fired_date = target_trading_date_for_session(mkt.session, self.market) or mkt.session.et_date_str
        tr.etf_fired_nav = round(mkt.nav, 4)
        for l in tr.etf_legs:
            if l.symbol in qtys:
                l.halt_reason = ""
                l.est_price = round(mkt.prices[l.symbol], 4)
        with self.db.atomic():
            self._bind_etf_basket_account(tr.etf_basket_id, resuming=new_legs is None)
            self.db.save_bot(bot)
            if idempotency_key:
                self.db.set_kv("etf_gap_intent:" + tr.etf_basket_id, idempotency_key)
                self.db.set_kv("etf_manual_trigger:" + idempotency_key, json.dumps(
                    dict(bot_id=bot.id, basket_id=tr.etf_basket_id, tranche_index=tr.index)))
        if must_queue:
            return [self._queue_etf_basket(bot, "tranche", tr.index, tr, "BUY", qtys, mkt, reason)]
        return self._send_fired_basket(bot, "tranche", tr.index, tr, "BUY", qtys, mkt, reason, idempotency_key,
                                       manual_buy=raise_on_cash)

    def _fire_etf_tier(self, bot: BotConfig, tier: TakeProfitTierState, mkt: ETFMarket, reason: str) -> list[dict[str, Any]]:
        settings = self.db.get_settings()
        if self.is_kill_switch_active(settings) or bot.is_paused or bot.status == "paused":
            return []
        if self._etf_market_blocker(mkt, for_exit=True):
            return []  # A8: a halted constituent alone never freezes the healthy legs' exits
        must_queue = self._must_queue_for_rth(mkt.session)
        if not must_queue and self._check_broker_healthy_for_order() is not None:
            return []
        # Never buy into a basket that is being sold
        events = self._stop_etf_buys_for_exit(bot.id)
        bot = self.db.get_bot(bot.id) or bot
        tier = next(t for t in bot.tp_tiers if t.tier == tier.tier)
        orders, comps = self._etf_inflight(bot.id)
        resuming = bool(tier.etf_fired_date and (
            (tier.filled_shares > 0 and tier.tier != 3)
            or any(l.halt_reason and l.halt_reason not in _RESUMABLE_HALTS for l in tier.etf_legs)
        ))
        if resuming:
            qtys = {
                l.symbol: self._etf_missing(tier, l, orders, comps)
                for l in tier.etf_legs
                if l.halt_reason in _RESUMABLE_HALTS and not self._etf_leg_held(l, mkt.session)
            }
        else:
            held = {l.symbol: l.user_hold_date for l in tier.etf_legs if self._etf_leg_held(l, mkt.session)}
            rows = [
                (c.symbol, c.shares, self._free_etf_bot_shares(bot, c.symbol), mkt.prices.get(c.symbol) or c.avg_cost, c.target_weight_pct)
                for c in bot.etf_constituents
                if c.shares > 0
            ]
            # 33.3% of the ORIGINAL position per tier, exactly like ordinary bots: TP2 sells half of what TP1 left
            rest = sum(t.sell_ratio_pct for t in bot.tp_tiers if t.tier >= tier.tier) or 100.0
            qtys = allocate_rebalancing_sell(rows, 100.0 if tier.tier == 3 else tier.sell_ratio_pct / rest * 100.0)
            names = {c.symbol: c for c in bot.etf_constituents}
            tier.etf_legs = [
                ETFBasketLeg(
                    symbol=s, name_zh=names[s].name_zh, target_weight_pct=names[s].target_weight_pct,
                    est_price=round(mkt.prices.get(s) or names[s].avg_cost, 4), planned_shares=q, user_hold_date=held.get(s),
                )
                for s, q in qtys.items()
            ]
            tier.etf_basket_id = f"ebs-{uuid.uuid4().hex[:10]}"
            if tier.tier != 3:
                tier.filled_shares = 0
            tier.planned_shares = tier.filled_shares + sum(qtys.values())
            qtys = {s: q for s, q in qtys.items() if s not in held}
        qtys = {s: q for s, q in qtys.items() if q > 0}
        if not qtys:
            if not resuming and not tier.etf_legs and tier.tier != 3:
                # Position too small to carve a share out: this tier is done, the trailing stop covers the rest
                tier.etf_fired_date = None
                tier.status = "filled"
                tier.planned_shares = 0
                self._maybe_arm_etf_trailing(bot, mkt.nav)
                self.db.save_bot(bot)
            return events
        tier.etf_fired_date = target_trading_date_for_session(mkt.session, self.market) or mkt.session.et_date_str
        tier.etf_fired_nav = round(mkt.nav, 4)
        for l in tier.etf_legs:
            if l.symbol in qtys:
                l.halt_reason = ""
                l.est_price = round(mkt.prices.get(l.symbol) or l.est_price, 4)
        with self.db.atomic():
            self._bind_etf_basket_account(tier.etf_basket_id, resuming=resuming)
            self.db.save_bot(bot)
        # A dropped constituent may have no live price; it is refilled once it trades again
        # Wave 1 (5): exits only need a live stream + today's contract (a locked limit-down leg still queues its sell)
        sendable = {s: q for s, q in qtys.items() if s in mkt.prices and self._is_quote_exit_tradable(mkt.quotes[s], mkt.session)}
        if must_queue:
            return events + [self._queue_etf_basket(bot, "tp_tier", tier.tier, tier, "SELL", qtys, mkt, reason)]
        return events + self._send_fired_basket(bot, "tp_tier", tier.tier, tier, "SELL", sendable, mkt, reason, None)

    def _send_fired_basket(
        self, bot: BotConfig, kind: LegType, index: int, b: BasketState, action: Literal["BUY", "SELL"], qtys: dict[str, int],
        mkt: ETFMarket, reason: str, idempotency_key: Optional[str], *, manual_buy=False,
    ) -> list[dict[str, Any]]:
        basket_id = b.etf_basket_id or ""
        try:
            rows = self._send_etf_basket(
                bot, leg_type=kind, leg_index=index, basket_id=basket_id, action=action, qtys=qtys, prices=mkt.prices,
                note=f"自組ETF {bot.symbol}｜{reason}", idempotency_key=idempotency_key,
            )
        except MutationCancelledError:
            # Caller gave up. If nothing left yet, put the batch back to waiting; otherwise the refill logic finishes it.
            if not self.db.list_orders_by_etf_basket(basket_id):
                fresh = self.db.get_bot(bot.id)
                fb = self._find_etf_basket(fresh, kind, index) if fresh else None
                if fresh is not None and fb is not None:
                    with self.db.atomic():
                        self._unfire_etf_basket(fb)
                        self.db.save_bot(fresh)
                        if idempotency_key:
                            self.db.delete_kv("etf_gap_intent:" + basket_id)
                            self.db.delete_kv("etf_manual_trigger:" + idempotency_key)
            raise
        with self.db.atomic():
            self._record_etf_send(bot.id, kind, index, rows)
            refills = [c for c in self.db.list_compensation_orders_by_basket(basket_id)
                       if c.bot_id == bot.id and c.cycle_count == bot.cycle_count and c.action == action
                       and c.source == "bot" and c.status in ("queued", "processing", "resting_limit")]
            if manual_buy and not refills and not any(r["sent"] or r["status"] in _UNCLEAR for r in rows):
                fresh = self.db.get_bot_checked(bot.id)
                fb = self._find_etf_basket(fresh, kind, index) if fresh else None
                if fb and fb.etf_basket_id == basket_id:
                    self._unfire_etf_basket(fb)
                    fb.status = "waiting"
                    self.db.save_bot(fresh)
                    self.db.delete_kv("etf_gap_intent:" + basket_id)
                    if idempotency_key:
                        self.db.delete_kv("etf_manual_trigger:" + idempotency_key)
        if not refills and not any(r["sent"] or r["outcome"] in ("rejected", "unknown") for r in rows):
            return []
        title = f"第 {index} 批買進" if kind == "tranche" else (b.label if isinstance(b, TakeProfitTierState) else "賣出")
        return [self._etf_basket_event(self.db.get_bot(bot.id) or bot, action, reason, rows, title=title, refills=refills)]

    def _stop_etf_buys_for_exit(self, bot_id: str) -> list[dict[str, Any]]:
        orders, comps = self._etf_inflight(bot_id)
        buys = [o for o in orders if o.action == "BUY" and o.status in ("submitted", "partially_filled")]
        if not buys and not any(c.action == "BUY" for c in comps):
            return []
        self._halt_etf_baskets(bot_id, _HALT_SELLING, "BUY")
        self.db.cancel_compensation_orders_for_bot(bot_id, "停利觸發，取消尚未買進的排隊單（不反向買進）", action="BUY")
        events: list[dict[str, Any]] = []
        for o in buys:
            events.extend(self._request_cancel_order(o, "停利觸發，撤銷未成交買單（不反向買進）")[3])
        self._refresh_etf_bot(bot_id)
        return events

    # ---------- Queue: next-open baskets and same-day refills ----------

    def _size_etf_comp(self, item, qty, price=None):
        item.quantity = qty
        if self.market == "TW" and item.action == "BUY":
            limit = self._round_market_price(
                (price or item.original_trigger_price) * (1 + item.slippage_limit_pct / 100),
                item.symbol, "up", clamp_limits=False,
            )
            item.budget_cap_usd = self._calc_fees(
                "BUY", qty, limit, symbol=item.symbol, tif=item.tif,
            ).buy_cash_reserve_net if qty else 0.0
        return item

    def _new_etf_comp(
        self, bot: BotConfig, kind: LegType, index: int, b: BasketState, action: Literal["BUY", "SELL"], leg: ETFBasketLeg,
        qty: int, session: MarketSessionInfo, reason: str, *, gap: bool,
    ) -> QueuedCompensationOrder:
        settings = self.db.get_settings()
        item = QueuedCompensationOrder(
            id=f"comp-{uuid.uuid4().hex[:10]}",
            source="bot",
            bot_id=bot.id,
            bot_name=bot.name,
            symbol=leg.symbol,
            action=action,
            leg_type=kind,  # type: ignore[arg-type]
            leg_index=index,
            cycle_count=bot.cycle_count,
            etf_basket_id=b.etf_basket_id,
            custom_etf_id=bot.custom_etf_id,
            is_gap_fill=gap,
            retry_count=leg.attempts if gap else 0,
            next_retry_at=self._etf_retry_at(leg, kind, index) if gap else None,
            is_trailing_stop=kind == "tp_tier" and index == 3,
            quantity=qty,
            original_trigger_price=round(leg.est_price, 2),
            max_chase_pct=settings.max_buy_gap_chase_pct,
            max_drop_pct=settings.max_sell_gap_drop_pct,
            slippage_limit_pct=bot.slippage_limit_pct,
            tif=self._default_tif(),
            reason=reason,
            queued_session=session.session,
            scheduled_open_tw="盤中自動補單" if gap else session.next_rth_exec_tw,
            target_et_date=b.etf_fired_date,
            created_at=utc_now_iso(),
        )
        if gap and b.etf_basket_id:
            if key := self.db.get_kv("etf_gap_intent:" + b.etf_basket_id):
                item.intent_id = f"{key}|gap:{leg.symbol}"
        if self.market == "TW":
            schedule_tw_comp(item, session)
        return self._size_etf_comp(item, qty, leg.est_price)

    @staticmethod
    def _etf_retry_at(leg: ETFBasketLeg, kind: str, index: int) -> Optional[str]:
        if not leg.last_error:
            return None  # cancelled outside GridTrader: put it back on the next tick
        base, cap = (30, 120) if (kind == "tp_tier" and index == 3) else (60, 600)
        delay = min(base * 2 ** min(max(leg.attempts - 1, 0), 6), cap)
        return (datetime.now(timezone.utc) + timedelta(seconds=delay)).isoformat()

    def _queue_etf_basket(
        self, bot: BotConfig, kind: LegType, index: int, b: BasketState, action: Literal["BUY", "SELL"], qtys: dict[str, int],
        mkt: ETFMarket, reason: str,
    ) -> dict[str, Any]:
        legs = {l.symbol: l for l in b.etf_legs}
        with self.db.atomic():
            rows = [
                self._new_etf_comp(
                    bot, kind, index, b, action, legs[s], q, mkt.session,
                    f"[{mkt.session.label_zh}] 自組ETF {bot.symbol}｜{reason}", gap=False,
                )
                for s, q in qtys.items()
            ]
            for c in rows:
                self.db.save_compensation_order(c)
            fresh = self.db.get_bot(bot.id) or bot
            self._refresh_etf_basket_status(fresh)
            self.db.save_bot(fresh)
        ev = {
            "event": "etf_bot_basket_queued",
            "queued": True, "queued_comp_ids": [c.id for c in rows], "queued_shares": sum(c.quantity for c in rows),
            "sent_quantity": 0, "unknown": False,
            "etf_basket": True,
            "bot_id": bot.id,
            "bot_name": bot.name,
            "ticker": bot.symbol,
            "symbol": bot.symbol,
            "action": action,
            "queued_count": len(rows),
            "scheduled_open_tw": mkt.session.next_rth_exec_tw,
            "legs": [
                {"symbol": c.symbol, "action": action, "quantity": c.quantity, "limit_price": c.original_trigger_price} for c in rows
            ],
            "message": reason,
        }
        self._emit("etf_bot_basket_queued", ev)
        return ev

    def _queue_etf_gaps(self, bot_id: str, *, only_basket_id=None) -> list[dict[str, Any]]:
        """Queue a same-day refill for every fired constituent that is simply missing (rejected, expired, cancelled
        outside GridTrader, interrupted). Halted, user-held and unclear constituents are left alone."""
        bot = self.db.get_bot(bot_id)
        if bot is None:
            return []
        session = self.get_market_session()
        if self._must_queue_for_rth(session):
            return []  # refills are sent while the market is open; anything missing carries over to the next day (A8)
        killed = self.is_kill_switch_active()
        added: list[QueuedCompensationOrder] = []
        with self.db.atomic():
            bot = self.db.get_bot_checked(bot_id)
            if not bot:
                return []
            self._refresh_etf_basket_status(bot)
            orders, comps = self._etf_inflight(bot.id)
            for kind, idx, b in self._etf_baskets(bot):
                if not b.etf_fired_date or b.status == "skipped":
                    continue
                if only_basket_id and only_basket_id != b.etf_basket_id:
                    continue
                if any(o.etf_basket_id == b.etf_basket_id and o.status in _UNCLEAR for o in orders):
                    continue
                action: Literal["BUY", "SELL"] = "BUY" if kind == "tranche" else "SELL"
                rejected = None
                for l in b.etf_legs:
                    missing = self._etf_missing(b, l, orders, comps)
                    if missing <= 0 or l.halt_reason or self._etf_leg_held(l, session):
                        continue
                    if action == "BUY":
                        # Older ledgers may have committed a rejection before
                        # recording its halt. Read history once per missing basket.
                        if rejected is None:
                            rejected = {o.symbol: o for o in self.db.list_orders_by_etf_basket(b.etf_basket_id)
                                        if o.action == "BUY" and o.status == "rejected" and o.reject_category
                                        and o.reject_category not in _RETRYABLE_REJECTS}
                        if failed := rejected.get(l.symbol):
                            self._record_etf_rejection(l, action, failed.note, failed.reject_category)
                            continue
                    if action == "BUY" and l.attempts >= MAX_GAP_RETRIES:
                        l.halt_reason = f"{_HALT_CAP}（{MAX_GAP_RETRIES} 次），{l.last_error}"
                        continue
                    if killed or (action == "BUY" and bot.buy_paused):
                        l.halt_reason = _HALT_KILL if killed else _HALT_BUY_PAUSED
                        continue
                    if action == "SELL":
                        missing = min(missing, self._free_etf_bot_shares(bot, l.symbol))
                        if missing <= 0:
                            continue
                    why = f"前次失敗：{l.last_error}" if l.last_error else "委託未成交即結束"
                    comp = self._new_etf_comp(
                        bot, kind, idx, b, action, l, missing, session,
                        f"自組ETF {bot.symbol} 缺口{'補買' if action == 'BUY' else '補賣'}（{why}）", gap=True,
                    )
                    if self.db.comp_cancelled(comp):
                        continue
                    self.db.save_compensation_order(comp)
                    added.append(comp)
            self._refresh_etf_basket_status(bot)
            self.db.save_bot(bot)
        if added:
            self._emit("compensation_queued", {"items": [c.model_dump() for c in added]})
        return [c.model_dump() for c in added]

    def _close_etf_comp(self, c: QueuedCompensationOrder, status: str, note: str) -> None:
        c.status = status  # type: ignore[assignment]
        c.resolution_note = note
        c.resolved_at = utc_now_iso()
        self.db.save_compensation_order(c)

    def _process_etf_bot_compensations(
        self, items: list[QueuedCompensationOrder], settings: AppSettings, *, force: bool
    ) -> list[dict[str, Any]]:
        """Send next-open baskets (after re-checking the NAV as a whole) and due same-day refills."""
        if not items or self._check_broker_healthy_for_order() is not None:
            return []
        events: list[dict[str, Any]] = []
        ready: dict[str, Optional[ETFMarket]] = {}
        all_queued = self.db.list_compensation_orders(status="queued")
        for item in sorted(items, key=lambda c: (c.created_at, c.id)):
            live = self.db.get_compensation_order(item.id)
            if live is None or live.status != "queued":
                continue
            item = live
            if self._quarantine_foreign_comp(item, events):
                continue
            bot = self.db.get_bot(item.bot_id or "")
            b = self._find_etf_basket(bot, item.leg_type, item.leg_index) if bot else None
            if bot is None or b is None or item.cycle_count != bot.cycle_count or b.etf_basket_id != item.etf_basket_id:
                self._close_etf_comp(item, "cancelled_user", "對應的機器人批次已結束，取消排隊單")
                continue
            if bot.is_paused or bot.status == "paused" or (item.action == "BUY" and bot.buy_paused):
                self._close_etf_comp(item, "cancelled_user", "機器人已暫停或停止加碼，取消排隊單")
                self._halt_etf_baskets(bot.id, _HALT_PAUSED if bot.is_paused else _HALT_BUY_PAUSED, item.action)
                continue
            later = {
                q.id for q in all_queued if q.action == "BUY" and (q.created_at, q.id) > (item.created_at, item.id)
            }
            if not item.is_gap_fill:
                basket_id = str(item.etf_basket_id)
                if basket_id not in ready:
                    ready[basket_id] = self._check_etf_open_basket(bot, b, item, later, settings, events)
                if ready[basket_id] is None:
                    continue
                item = self.db.get_compensation_order(item.id) or item
                if item.status != "queued":
                    continue
            elif item.next_retry_at and not force:
                try:
                    if datetime.now(timezone.utc) < datetime.fromisoformat(item.next_retry_at):
                        continue
                except ValueError:
                    pass
            ev = self._run_etf_comp(item, later, settings)
            if ev:
                events.append(ev)
        return events

    def _check_etf_open_basket(
        self, bot: BotConfig, b: BasketState, item: QueuedCompensationOrder, later: set[str], settings: AppSettings,
        events: list[dict[str, Any]],
    ) -> Optional[ETFMarket]:
        """Judge an off-hours basket once, as one instrument, at the open. None = not now (kept or released)."""
        try:
            mkt = self._snapshot_etf_market(self._load_bot_etf(bot.custom_etf_id or ""), bot)
        except ValueError as exc:
            logger.warning("Open basket of %s skipped: %s", bot.id, exc)
            return None
        preopen_sell = bool(
            item.action == "SELL" and self.market == "TW" and getattr(mkt.session, "is_preopen_auction", False)
        )
        if preopen_sell:
            # Red-team P1-13: 08:30 exit baskets are judged on today's reference prices (no print exists yet)
            if not self._etf_preopen_refs_ready(mkt):
                return None
            if item.is_trailing_stop and self._etf_reference_nav_above_line(bot, mkt):
                return None  # today's reference NAV is back above the stop line: 09:00's real prints decide
            return mkt
        # Exits only need a live stream + today's contract (a locked limit-down constituent still sells)
        if self._etf_market_blocker(mkt, for_exit=item.action == "SELL"):
            return None
        fired = float(b.etf_fired_nav or mkt.nav)
        cur = self._cur()
        mine = [c for c in self._etf_inflight(bot.id)[1] if c.etf_basket_id == b.etf_basket_id and c.status == "queued"]

        def release(status: str, note: str, event: str) -> None:
            for c in mine:
                self._close_etf_comp(c, status, note)
            fresh = self.db.get_bot(bot.id) or bot
            fb = self._find_etf_basket(fresh, item.leg_type, item.leg_index)
            if fb is not None:
                self._unfire_etf_basket(fb)
                fb.status = "armed" if (item.is_trailing_stop and fresh.trailing_armed) else "waiting"
                self.db.save_bot(fresh)
            events.append({"event": event, "item": {**item.model_dump(), "symbol": bot.symbol, "resolution_note": note}})

        # Wave 2 (A8): no velocity brake and no "NAV gapped -> cancel the whole basket": every leg is sent with its own
        # cap / floor (fire-time price +/- tolerance) and simply rests there if the market gapped away.
        _ = fired
        if item.action == "BUY":
            fresh = self.db.get_bot(bot.id) or bot
            tr = self._find_etf_basket(fresh, item.leg_type, item.leg_index)
            if not isinstance(tr, TrancheState):
                return None
            # Re-size at opening prices: never more than reserved, never above the batch budget
            fee_rate, min_fee = self._effective_buy_fee_rate(settings), self._etf_min_fee(settings)
            sized = {
                l.symbol: l.planned_shares
                for l in plan_basket_buy(
                    tr.allocated_usd, self._etf_leg_specs(mkt.etf.constituents, mkt.prices, bot.slippage_limit_pct),
                    fee_rate, min_fee, keep_every_leg=True, tw_settings=settings if self.market == "TW" else None,
                )
            }
            need = 0.0
            queued = {c.symbol: c for c in mine}
            basket_orders = [o for o in self._etf_inflight(bot.id)[0] if o.etf_basket_id == b.etf_basket_id]
            for l in tr.etf_legs:
                c = queued.get(l.symbol)
                if c is None or c.is_gap_fill:
                    continue  # red-team P1-12: a partly-sent leg is already sized (its row = what is still unsent)
                # Shares already working at the broker stay part of the plan (never re-bought on re-entry)
                live_l = sum(max(o.quantity - o.filled_quantity, 0) for o in basket_orders if o.symbol == l.symbol)
                want = min(c.quantity, sized.get(l.symbol, 0))
                l.planned_shares = l.filled_shares + live_l + want
                l.est_price = round(mkt.prices[l.symbol], 4)
                self._size_etf_comp(c, want, l.est_price)  # keep the original trigger as the price cap anchor
                if self.market == "TW":
                    need += c.budget_cap_usd
                elif want > 0:
                    need += self._calc_fees(
                        "BUY", want, round(l.est_price * (1.0 + bot.slippage_limit_pct / 100.0), 2), symbol=l.symbol
                    ).buy_cash_reserve_net
            gate = self._evaluate_buy_cash_gate(
                round(need, 2), exclude_comp_ids={c.id for c in mine} | later, symbol=bot.symbol,
                notify_on_block=True, respect_fail_cache=True,
            )
            if not gate["allowed"]:
                for c in mine:
                    db_c = self.db.get_compensation_order(c.id) or c
                    db_c.cash_deferred = gate.get("block_code") == "insufficient_cash"
                    db_c.rested_during_real_rth = mkt.session.can_execute_rth_now
                    db_c.rested_et_date = mkt.session.et_date_str
                    db_c.resolution_note = str(gate["reason"])
                    self.db.save_compensation_order(db_c)
                return None
            tr.etf_fired_nav = round(mkt.nav, 4)
            for c in mine:
                if c.is_gap_fill:
                    continue
                if c.quantity > 0:
                    self.db.save_compensation_order(c)
                else:
                    self._close_etf_comp(c, "failed", "開盤重算後預算不足 1 股")
            self._refresh_etf_basket_status(fresh)
            self.db.save_bot(fresh)
            return mkt
        if item.is_trailing_stop:
            line = round(bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2)
            if mkt.nav > line:
                release(
                    "expired_unfilled",
                    f"開盤淨值 {cur}{mkt.nav:.2f} 已站回移動停利線 {cur}{line:.2f} 之上，{'非交易時段' if self.market == 'TW' else '非正規盤'}觸發失效，續抱追蹤",
                    "trailing_stop_comp_released",
                )
                return None
            return mkt
        # Take-profit basket: never cancelled by a gap-down; each leg rests at its floor (A2-comp / A8)
        return mkt

    def _etf_dispatch_state(self, item):
        """Refresh after any quote RPC and before claiming or sending a queued leg."""
        live = self.db.get_compensation_order(item.id)
        if not live or live.status != item.status or self.db.cancel_comp_if_marked(live):
            return None
        bot = self.db.get_bot_checked(item.bot_id or "")
        b = self._find_etf_basket(bot, item.leg_type, item.leg_index) if bot else None
        leg = next((l for l in b.etf_legs if l.symbol == item.symbol), None) if b else None
        if (not bot or not leg or b.status == "skipped" or b.etf_basket_id != item.etf_basket_id or bot.cycle_count != item.cycle_count
                or bot.is_paused or bot.status == "paused" or (bot.buy_paused and item.action == "BUY")):
            self._close_etf_comp(item, "cancelled_user", "對應機器人或批次已停止，取消排隊單")
            return None
        if self._etf_leg_held(leg, self.get_market_session()):
            self._close_etf_comp(item, "cancelled_user", "使用者已手動撤單，今日不再補單")
            return None
        if item.action == "BUY" and max(item.retry_count, leg.attempts) >= MAX_GAP_RETRIES and not leg.halt_reason:
            leg.halt_reason = f"{_HALT_CAP}（{MAX_GAP_RETRIES} 次），{leg.last_error}"
            self.db.save_bot(bot)
        if leg.halt_reason:
            failed = leg.halt_reason.startswith((_HALT_REJECT, _HALT_CAP))
            self._close_etf_comp(item, "failed" if failed else "cancelled_user", leg.halt_reason)
            return None
        orders, comps = self._etf_inflight(bot.id)
        if any(o.etf_basket_id == b.etf_basket_id and o.status in _UNCLEAR for o in orders):
            if item.status == "processing":
                item.status = "queued"
                self.db.save_compensation_order(item)
            return None
        qty = min(live.quantity, self._etf_missing(b, leg, orders, comps, exclude_comp_id=item.id))
        if qty <= 0:
            self._close_etf_comp(item, "executed", "缺口已補齊")
            return None
        return bot, qty

    def _run_etf_comp(
        self, item: QueuedCompensationOrder, later: set[str], settings: AppSettings
    ) -> Optional[dict[str, Any]]:
        """Send one queued constituent. The row is reused across attempts; real progress comes from the orders."""
        state = self._etf_dispatch_state(item)
        if not state:
            return None
        bot, qty = state

        def defer(note: str, seconds: int = 60) -> None:
            with self.db.atomic():
                if self.db.cancel_comp_if_marked(item):
                    return
                item.status = "queued"
                item.planned_exec_qty = None
                item.resolution_note = note
                item.next_retry_at = (datetime.now(timezone.utc) + timedelta(seconds=seconds)).isoformat()
                self.db.save_compensation_order(item)

        quote = self.broker.get_quote(item.symbol)
        session = self.get_market_session()
        preopen = bool(self.market == "TW" and getattr(session, "is_preopen_auction", False))
        if preopen and item.action == "SELL":
            # Red-team P1-13: an exit leg joins the 08:30 call auction from today's contract (no print exists yet);
            # a Tier 3 stop leg queues at today's limit-down like ordinary bots, unless today's reference NAV is
            # already back above the stop line (then 09:00's real prints decide).
            if quote.is_halted:
                return None
            try:
                ref_today = float(self.broker.get_reference_price(item.symbol) or 0.0)
            except Exception:
                ref_today = 0.0
            if ref_today <= 0 and not self._is_paper_broker():
                return None
            px_pre = ref_today or float(quote.prev_close or quote.price or 0.0)
            if px_pre <= 0:
                return None
            if item.is_trailing_stop:
                if self._etf_reference_nav_above_line(bot, None):
                    return None
                ld_t, _lu_t = self._get_tw_price_limits(item.symbol)
                if ld_t and ld_t > 0:
                    px_pre = float(ld_t)
            px = px_pre
        else:
            # Exits accept a locked limit-down / not-yet-opened constituent while the stream is alive (P1-13)
            tradable = (
                self._is_quote_exit_tradable(quote, session)
                if item.action == "SELL"
                else self._is_quote_tradable(quote, require_rth_ready=True)
            )
            if not tradable:
                return None
            px = float(quote.price)
        ref, cur = float(item.original_trigger_price), self._cur()
        # Wave 2 (A8): a gap never defers / cancels a leg — it is SENT and rests at its cap (BUY) / floor (TP SELL).
        # Trailing-stop legs have no floor (protective exit, no 8% stop-chasing threshold).
        bound: Optional[float] = None
        if ref > 0 and item.action == "BUY":
            bound = ref * (1.0 + item.max_chase_pct / 100.0)
        elif ref > 0 and item.action == "SELL" and not item.is_trailing_stop:
            bound = ref * (1.0 - item.max_drop_pct / 100.0)
        with self.db.atomic():
            if not self.db.claim_compensation_order(item.id, "queued"):
                return None
            item.status = "processing"
            state = self._etf_dispatch_state(item)
            if not state:
                return None
            bot, qty = state
        label = f"缺口補單第 {item.retry_count + 1} 次" if item.is_gap_fill else "開盤補償"
        try:
            row = self._execute_etf_bot_leg(
                bot, leg_type=item.leg_type, leg_index=item.leg_index, basket_id=str(item.etf_basket_id),  # type: ignore[arg-type]
                symbol=item.symbol, action=item.action, quantity=qty, ref_price=px, note=f"自組ETF {bot.symbol}｜{label}",
                comp_id=item.id, exclude_comp_ids={item.id} | later, quiet_reject=item.retry_count > 0,
                price_bound=bound,
            )
        except MutationCancelledError:
            defer("請求逾時中止，保留排隊待下次執行", 5)
            raise
        except Exception as exc:
            # Whatever did reach the broker exists as an order row, so a retry only ever sends what is still missing
            logger.exception("ETF bot queue item %s failed", item.id)
            # Red-team P1-12: from now on this row is a refill of what is STILL missing (never re-planned / re-bought)
            fresh_bot = self.db.get_bot(bot.id) or bot
            fb = self._find_etf_basket(fresh_bot, item.leg_type, item.leg_index)
            fleg = next((l for l in fb.etf_legs if l.symbol == item.symbol), None) if fb else None
            if fb is not None and fleg is not None:
                f_orders, f_comps = self._etf_inflight(bot.id)
                still = self._etf_missing(fb, fleg, f_orders, f_comps, exclude_comp_id=item.id)
                if still <= 0:
                    self._close_etf_comp(item, "executed", "缺口已補齊")
                    return None
                self._size_etf_comp(item, min(int(item.quantity), still), px)
            item.is_gap_fill = True
            defer(f"執行異常，稍後重試：{exc}")
            return None
        outcome, rest = row["outcome"], qty - int(row["sent"])
        if outcome == "cancelled_user" or self.db.cancel_comp_if_marked(item):
            return None
        if outcome == "cancelled":
            self._close_etf_comp(item, "executed", row["message"])
        elif outcome == "ok" and rest <= 0:
            self._close_etf_comp(item, "executed", f"{label}已送出 {qty:,} 股（限價 {cur}{row['limit_price']:.2f}）")
        elif outcome == "unknown":
            item.is_gap_fill = True
            defer("同籃委託待券商核對，確認後僅續補未送出的股數", 5)
        elif outcome in ("cash", "disposition"):
            # Wave 2 (A11/A4): wait (retry every 5 minutes) until funds arrive / the disposition clears
            item.wait_code = "cash_wait" if outcome == "cash" else "disposition_buy_hold"
            if int(row["sent"]) > 0:
                # Red-team P1-12: part of the whole+odd split already went out -> the row keeps ONLY the unsent
                # remainder and becomes a refill, so the next round never re-sizes / re-buys what was sent
                self._size_etf_comp(item, max(rest, 0), px)
                item.is_gap_fill = True
            defer(f"{row['message']}（保留意圖，自動續等）", 300)
        else:
            self._size_etf_comp(item, rest, px)
            if outcome == "rejected":
                item.retry_count += 1
                fresh = self.db.get_bot_checked(bot.id)
                basket = self._find_etf_basket(fresh, item.leg_type, item.leg_index) if fresh else None
                halt = next((l.halt_reason for l in basket.etf_legs if l.symbol == item.symbol), "") if (
                    basket and basket.etf_basket_id == item.etf_basket_id) else ""
                if halt:
                    self._close_etf_comp(item, "failed", halt)
                    self._refresh_etf_bot(bot.id)
                    return {"event": "compensation_failed", "item": item.model_dump(), "reason": halt}
            base, cap = (30, 120) if item.is_trailing_stop else (60, 600)
            item.is_gap_fill = True
            defer(
                f"第 {max(item.retry_count, 1)} 次未成功：{row['message'] or '部分送出'}，當日將自動重試",
                min(base * 2 ** min(max(item.retry_count - 1, 0), 6), cap),
            )
        self._refresh_etf_bot(bot.id)
        if row["sent"] <= 0:
            return None
        retained = self.db.get_compensation_order(item.id)
        refills = [retained] if retained and retained.status == "queued" and outcome != "unknown" else []
        return self._etf_basket_event(self.db.get_bot(bot.id) or bot, item.action, label, [row],
                                      title=label, refills=refills)

    def _alert_etf_stop_unfilled(self, bot: BotConfig, symbol: str, reason: str) -> None:
        key = f"etf-stop:{bot.id}:{symbol}"
        now_m = time.monotonic()
        last = self._untradable_rth_last_alert.get(key)
        if last is not None and now_m - last < 900.0:
            return
        self._untradable_rth_last_alert[key] = now_m
        ev = {"event": "trailing_stop_unfilled_alert", "bot_id": bot.id, "symbol": f"{bot.symbol}/{symbol}", "reason": reason}
        self._emit("trailing_stop_unfilled_alert", ev)
        self._push_notifications([ev])

    def _reprice_etf_stop_orders(self, bot: BotConfig, t3: TakeProfitTierState, mkt: ETFMarket) -> list[dict[str, Any]]:
        """A trailing-stop limit that the market fell through must not just sit there: pull it, the refill re-prices it."""
        events: list[dict[str, Any]] = []
        now = datetime.now(timezone.utc)
        for o in self._etf_inflight(bot.id)[0]:
            px = mkt.prices.get(o.symbol, 0.0)
            if o.etf_basket_id != t3.etf_basket_id or o.status not in ("submitted", "partially_filled") or not 0 < px < o.limit_price:
                continue
            leg = next((l for l in t3.etf_legs if l.symbol == o.symbol), None)
            try:
                born = datetime.fromisoformat(o.created_at)
                age = (now - (born if born.tzinfo else born.replace(tzinfo=timezone.utc))).total_seconds()
            except ValueError:
                age = 0.0
            # Wave 2 (A2): chase to the end — no attempt cap, no 8% stop; cadence = 45 s or the disposition interval
            if leg is None or age < self._exit_reprice_cooldown_sec(o.symbol):
                continue
            fresh = self.db.get_bot(bot.id) or bot
            for t in fresh.tp_tiers:
                for l in t.etf_legs if t.tier == 3 else ():
                    if l.symbol == o.symbol:
                        l.attempts += 1
                        l.last_error = ""
            self.db.save_bot(fresh)
            events.extend(self._request_cancel_order(o, f"移動停利限價 {self._cur()}{o.limit_price:.2f} 遭跌穿未成交，撤單重掛")[3])
        return events

    # ---------- Tick ----------

    def _evaluate_etf_bot(self, bot: BotConfig, settings: AppSettings, now_ts: Optional[float]) -> list[dict[str, Any]]:
        session = self.get_market_session()
        events: list[dict[str, Any]] = []
        _ = (settings, now_ts)
        # Wave 2 (A8): an unfinished basket carries over to the next trading days until complete or cancelled
        if any(b.etf_fired_date and b.status != "filled" for _k, _i, b in self._etf_baskets(bot)):
            self._queue_etf_gaps(bot.id)
            bot = self.db.get_bot(bot.id) or bot
        exit_only = False
        try:
            mkt = self._snapshot_etf_market(self._load_bot_etf(bot.custom_etf_id or ""), bot)
            blocker = self._etf_market_blocker(mkt)
            if blocker and bot.total_shares > 0 and mkt.nav_ok and not self._etf_market_blocker(mkt, for_exit=True):
                blocker, exit_only = "", True  # Wave 1 (5): stream alive -> exits keep working, buys wait
        except ValueError as exc:
            return events + self._alert_etf_blind(bot, session, str(exc))
        if blocker:
            return events + self._alert_etf_blind(bot, session, blocker)
        self._untradable_rth_since.pop(bot.id, None)
        nav = round(mkt.nav, 4)

        before = bot.model_dump_json()
        if bot.total_shares == 0 and bot.anchor_mode == "swing_high" and nav > bot.reference_high + 0.004:
            bot.reference_high = round(nav, 2)
            self._replan_unfired_etf_tranches(bot, mkt.etf, mkt.prices, nav)
        value = self._etf_bot_value(bot, mkt.prices)
        if bot.total_shares > 0:
            if round(nav, 2) > bot.trailing_high_price:
                bot.trailing_high_price = round(nav, 2)
            self._align_etf_avg_cost(bot, nav, value)
            self._rebuild_etf_tiers(bot)
            self._refresh_etf_basket_status(bot)
            self._maybe_arm_etf_trailing(bot, nav)
        if bot.model_dump_json() != before:
            self.db.save_bot(bot)

        exiting = bool(bot.tp_tiers) and bot.tp_tiers[-1].etf_fired_date is not None
        if not (bot.buy_paused or exiting or exit_only):
            events.extend(self._evaluate_etf_buys(bot, mkt, nav))
            bot = self.db.get_bot(bot.id) or bot
        if bot.is_paused or bot.strategy_type != "wide_grid" or bot.total_shares <= 0 or bot.total_cost_basis <= 0:
            return events
        return events + self._evaluate_etf_exits(bot, mkt, nav)

    @staticmethod
    def _etf_first_tranche_filled(bot):
        t1 = bot.tranches[0] if bot.tranches else None
        return bool(t1 and t1.status == "filled" and t1.filled_shares > 0
                    and bot.t1_anchor_price is not None and float(bot.t1_anchor_price) > 0)

    def _evaluate_etf_buys(self, bot: BotConfig, mkt: ETFMarket, nav: float) -> list[dict[str, Any]]:
        t1_locked = self._etf_first_tranche_filled(bot)
        for tr in bot.tranches:
            if bot.anchor_mode == "deep_dip" and tr.index > 1 and not t1_locked:
                break
            if tr.status != "waiting" or tr.planned_shares <= 0:
                continue
            if tr.etf_fired_date and not self._etf_can_resume(tr, mkt.session):
                continue  # its refills are queued, or the user is holding it today
            if nav > tr.trigger_price:
                break
            reason = f"觸及第 {tr.index} 批倒金字塔買點 {self._cur()}{tr.trigger_price:.2f}（合成淨值 {self._cur()}{nav:.2f}）"
            return self._fire_etf_tranche(bot, tr, mkt, reason)
        return []

    def _etf_preopen_refs_ready(self, mkt: ETFMarket) -> bool:
        """08:30: every current constituent has today's contract reference (or is halted, skipped at send time)."""
        if self._is_paper_broker():
            return True
        for c in mkt.etf.constituents:
            q = mkt.quotes.get(c.symbol)
            if q is not None and q.is_halted:
                continue
            try:
                if float(self.broker.get_reference_price(c.symbol) or 0.0) <= 0:
                    return False
            except Exception:
                return False
        return True

    def _etf_reference_nav_above_line(self, bot: BotConfig, mkt: Optional[ETFMarket]) -> bool:
        """Synthetic NAV priced at TODAY's contract references vs the trailing stop line (pre-open, P1-13 / P2-12).
        Unknown (missing reference / unverified NAV) -> False: never blocks a protective exit on a guess."""
        try:
            etf = mkt.etf if mkt is not None else self._load_bot_etf(bot.custom_etf_id or "")
        except ValueError:
            return False
        if bot.trailing_high_price <= 0:
            return False
        quotes: dict[str, Quote] = {}
        for c in etf.constituents:
            q = (mkt.quotes.get(c.symbol) if mkt is not None else None) or self.broker.get_quote(c.symbol)
            try:
                ref = float(self.broker.get_reference_price(c.symbol) or 0.0)
            except Exception:
                ref = 0.0
            if ref <= 0:
                return False
            quotes[c.symbol] = q.model_copy(update={"price": ref})
        nav_ref, _r, held, _m, _u = self._evaluate_etf_virtual_nav(etf, quotes)
        if held or nav_ref <= 0:
            return False
        line = round(bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2)
        return nav_ref > line + 1e-9

    def _etf_tier_blocked_only_by_halted(self, bot: BotConfig, tier: TakeProfitTierState, mkt: ETFMarket) -> bool:
        """Red-team P1-14: a fired TP tier whose every unfinished leg is a HALTED constituent (or one the user holds
        today) and whose healthy legs are all done no longer blocks TP2 / the trailing stop: one suspended stock must
        never freeze the protection of the rest of the basket. Its own leg is refilled once it trades again."""
        if not tier.etf_fired_date or not tier.etf_legs:
            return False
        unfinished = [l for l in tier.etf_legs if l.filled_shares < l.planned_shares]
        if not unfinished:
            return False
        for l in unfinished:
            q = mkt.quotes.get(l.symbol)
            if not ((q is not None and q.is_halted) or self._etf_leg_held(l, mkt.session)):
                return False
        blocked = {l.symbol for l in unfinished}
        orders, _comps = self._etf_inflight(bot.id)
        return not any(
            o.etf_basket_id == tier.etf_basket_id and o.symbol not in blocked for o in orders
        )

    def _arm_etf_trailing_past_halted(self, bot: BotConfig, mkt: ETFMarket, nav: float) -> bool:
        if bot.trailing_armed or bot.total_shares <= 0 or len(bot.tp_tiers) < 3:
            return False
        tiers = bot.tp_tiers[:2]
        if not all(t.status == "filled" or self._etf_tier_blocked_only_by_halted(bot, t, mkt) for t in tiers):
            return False
        bot.trailing_armed = True
        bot.trailing_high_price = max(bot.trailing_high_price, round(nav, 2))
        t3 = bot.tp_tiers[2]
        if not t3.etf_fired_date:
            t3.status = "armed"
        t3.target_price = round(bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2)
        if not bot.is_paused:
            bot.status = "trailing"
        self.db.save_bot(bot)
        return True

    def _evaluate_etf_exits(self, bot: BotConfig, mkt: ETFMarket, nav: float) -> list[dict[str, Any]]:
        t1, t2, t3 = bot.tp_tiers[:3]
        value = self._etf_bot_value(bot, mkt.prices)
        # The trigger is the basket's real return; avg_cost is the same number on the NAV scale, so chart and engine agree
        profit = (value - bot.total_cost_basis) / bot.total_cost_basis * 100.0
        cur = self._cur()
        for tier, pct in ((t1, bot.tp1_pct), (t2, bot.tp2_pct)):
            if tier.status == "filled" or self._etf_tier_blocked_only_by_halted(bot, tier, mkt):
                continue
            if tier.status != "waiting" or (tier.etf_fired_date and not self._etf_can_resume(tier, mkt.session)):
                return []
            if profit + 1e-9 < pct:
                return []
            return self._fire_etf_tier(
                bot, tier, mkt, f"第 {tier.tier} 階停利達標（整籃報酬 +{profit:.1f}% >= +{pct:g}%），優先賣出超重成分股再平衡"
            )
        if not bot.trailing_armed:
            if not self._arm_etf_trailing_past_halted(bot, mkt, nav):
                return []
            bot = self.db.get_bot(bot.id) or bot
            t3 = bot.tp_tiers[2]
        line_now = round(bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2)
        if t3.etf_fired_date and t3.status != "filled" and nav > line_now:
            return self._revert_etf_trailing_exit(bot, t3, nav, line_now)
        if t3.etf_fired_date and t3.status == "submitted":
            if getattr(mkt.session, "is_closing_auction", False):
                return []  # P0-7: no cancel/reprice churn inside the 13:25-13:30 closing call auction
            return self._reprice_etf_stop_orders(bot, t3, mkt)
        line = round(bot.trailing_high_price * (1.0 - bot.trailing_stop_pct / 100.0), 2)
        if t3.status != "armed" or nav > line or (t3.etf_fired_date and not self._etf_can_resume(t3, mkt.session)):
            return []
        return self._fire_etf_tier(
            bot, t3, mkt,
            f"移動停利觸發（合成淨值自高點 {cur}{bot.trailing_high_price:.2f} 回跌 -{bot.trailing_stop_pct:g}% 至 {cur}{line:.2f}），全數清倉",
        )

    def _revert_etf_trailing_exit(
        self, bot: BotConfig, t3: TakeProfitTierState, nav: float, line: float
    ) -> list[dict[str, Any]]:
        """Wave 2 (A2): NAV back above the stop line while the T3 basket is exiting -> pull its working orders and
        queued refills, then go back to `armed` (keep holding what is left)."""
        events: list[dict[str, Any]] = []
        orders, comps = self._etf_inflight(bot.id)
        all_gone = True
        for o in orders:
            if o.etf_basket_id == t3.etf_basket_id and o.status in ("submitted", "partially_filled", "cancel_pending"):
                confirmed, _p, _f, c_evs = self._request_cancel_order(o, "合成淨值站回移動停利線，撤銷出場單回到續抱")
                events.extend(c_evs)
                all_gone = all_gone and confirmed
            elif o.etf_basket_id == t3.etf_basket_id and o.status in _UNCLEAR:
                all_gone = False
        for c in comps:
            if c.etf_basket_id == t3.etf_basket_id and c.status == "queued":
                self._close_etf_comp(c, "cancelled_user", "合成淨值站回移動停利線，取消出場補單回到續抱")
        if not all_gone:
            return events
        fresh = self.db.get_bot(bot.id) or bot
        ft3 = next((t for t in fresh.tp_tiers if t.tier == 3), None)
        if ft3 is None or fresh.total_shares <= 0:
            return events
        self._unfire_etf_basket(ft3)
        ft3.status = "armed"
        self.db.save_bot(fresh)
        cur = self._cur()
        ev = {
            "event": "trailing_exit_reverted",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": bot.symbol,
            "reason": f"合成淨值 {cur}{nav:.2f} 站回移動停利線 {cur}{line:.2f} 之上，已撤回出場單並回到「已武裝」續抱",
        }
        self._emit("trailing_exit_reverted", ev)
        events.append(ev)
        return events

    def _alert_etf_blind(self, bot: BotConfig, session: MarketSessionInfo, why: str) -> list[dict[str, Any]]:
        """A held basket that cannot be priced has no working stop: say so after 5 minutes, then every 15."""
        if not session.is_rth or bot.total_shares <= 0:
            self._untradable_rth_since.pop(bot.id, None)
            return []
        now_m = time.monotonic()
        since = self._untradable_rth_since.setdefault(bot.id, now_m)
        last = self._untradable_rth_last_alert.get(bot.id)
        if now_m - since < 300.0 or (last is not None and now_m - last < 900.0):
            return []
        self._untradable_rth_last_alert[bot.id] = now_m
        mins = max(int((now_m - since) // 60), 5)
        ev = {
            "event": "quote_untradable_alert",
            "bot_id": bot.id,
            "bot_name": bot.name,
            "symbol": bot.symbol,
            "held_shares": bot.total_shares,
            "untradable_minutes": mins,
            "reason": (f"自組 ETF 機器人 {bot.name} 已連續 {mins} 分鐘無法取得有效合成淨值（{why}），"
                       "自動買賣與移動停利暫停。行情恢復後系統會自動繼續監控，如需立即出場請先核對券商持股及掛單。"),
        }
        self._emit("quote_untradable_alert", ev)
        self._push_notifications([ev])
        return [ev]

    # ---------- Manual one-tap orders ----------

    def _replay_etf_trigger(self, key, saved):
        raw = self.db.get_kv("etf_manual_trigger:" + key)
        if not raw:
            if not saved or not saved.get("etf_basket") or "queued_comp_ids" not in saved:
                return None
            # Pre-R30 cached receipts did not have a reverse lookup.
            comps = [self.db.get_compensation_order(cid) for cid in saved["queued_comp_ids"]]
            active = [c for c in comps if c and c.status in ("queued", "processing", "resting_limit")]
            return dict(saved, idempotent_replay=True, queued=bool(active),
                        queued_comp_ids=[c.id for c in active], queued_shares=sum(c.quantity for c in active))
        trigger = json.loads(raw)
        bot = self.db.get_bot_checked(trigger["bot_id"])
        basket_id, index = trigger["basket_id"], trigger["tranche_index"]
        if not bot:
            if saved:
                return dict(saved, idempotent_replay=True, queued=False, queued_comp_ids=[], queued_shares=0)
            raise ValueError("原機器人已移除，未重複下單")
        if not saved and not bot.is_paused and not bot.buy_paused:
            # The firing transaction may have committed before any leg was saved.
            # Recover only that basket, without dispatching or selecting another tranche.
            self._queue_etf_gaps(bot.id, only_basket_id=basket_id)
            bot = self.db.get_bot_checked(bot.id)
        orders = [o for o in self.db.list_orders_by_etf_basket(basket_id)
                  if o.bot_id == bot.id and o.leg_index == index and o.action == "BUY"]
        active = [c for c in self.db.list_compensation_orders_by_basket(basket_id)
                  if c.bot_id == bot.id and c.leg_index == index and c.action == "BUY"
                  and c.status in ("queued", "processing", "resting_limit") and not self.db.comp_cancelled(c)]
        rows = [dict(symbol=o.symbol, action=o.action, quantity=o.quantity, limit_price=o.limit_price,
                     fill_price=o.fill_price, sent=dispatched_quantity(o), filled=o.filled_quantity,
                     outcome="unknown" if o.status in _UNCLEAR else o.status if o.status in ("rejected", "cancelled") else "ok",
                     status=o.status, message="") for o in orders]
        # A crash can happen after the trigger commits and before the first order is saved.
        tranche = self._find_etf_basket(bot, "tranche", index)
        if tranche and tranche.etf_basket_id == basket_id:
            recorded = {o.symbol for o in orders}
            rows.extend(dict(symbol=l.symbol, action="BUY", quantity=l.planned_shares,
                             limit_price=l.est_price, fill_price=None, sent=0, filled=l.filled_shares,
                             outcome="deferred", status="deferred", message=l.last_error)
                        for l in tranche.etf_legs if l.symbol not in recorded and l.planned_shares)
        result = self._etf_basket_event(bot, "BUY", "此批次已記錄，未重複下單", rows,
                                        title=f"第 {index} 批買進", refills=active, emit=False)
        result.update(idempotent_replay=True, basket_id=basket_id, tranche_index=index)
        if not active:
            result.update(queued=False, queued_comp_ids=[], queued_shares=0)
        if (tranche and tranche.etf_basket_id == basket_id and tranche.etf_fired_date
                and tranche.status != "skipped" and not bot.is_paused and not bot.buy_paused
                and not self.is_kill_switch_active() and self._must_queue_for_rth()
                and any(l.symbol not in recorded and not l.halt_reason
                        and self._etf_missing(tranche, l, [], active)
                        and not self.db.get_kv(f"comp_rem_cancelled:{key}|gap:{l.symbol}")
                        for l in tranche.etf_legs)):
            result["has_pending_gap_intent"] = True
            result["message"] += "。此批次已觸發，系統將在下一個可交易時段自動補買尚未送出的股數。"
        return result

    def _place_manual_etf_bot_order(
        self, bot: BotConfig, action: str, quantity: Optional[int], sell_ratio_pct: Optional[float], budget_usd: Optional[float],
        eff_idem: Optional[str],
    ) -> dict[str, Any]:
        """Caller holds the engine lock and has checked kill switch, regular hours and the idempotency cache."""
        if eff_idem:
            sent = self.db.find_orders_by_idempotency_prefix(f"{eff_idem}|")
            if sent:
                rows = [
                    {"symbol": o.symbol, "action": o.action, "quantity": o.quantity, "limit_price": o.limit_price,
                     "fill_price": o.fill_price, "sent": dispatched_quantity(o), "filled": o.filled_quantity,
                     "outcome": "unknown" if o.status in _UNCLEAR else o.status if o.status in ("rejected", "cancelled") else "ok",
                     "status": o.status, "message": ""}
                    for o in sent
                ]
                return {**self._etf_basket_event(bot, action, "此請求先前已送出，未重複下單", rows, title="手動下單"), "idempotent_replay": True}
        etf = self._load_bot_etf(bot.custom_etf_id or "")
        if action == "SELL":
            # An exit uses actual inventory and each exchange quote, independent of the synthetic NAV.
            session = self.get_market_session()
            quotes = {}
            for c in bot.etf_constituents:
                if c.shares <= 0:
                    continue
                try:
                    quotes[c.symbol] = self.broker.get_quote(c.symbol)
                except MutationCancelledError:
                    raise
                except Exception:
                    logger.warning("ETF exit quote unavailable for %s", c.symbol, exc_info=True)
            prices = {s: q.price for s, q in quotes.items() if self._is_quote_exit_tradable(q, session)}
            if bot.total_shares and not prices:
                raise ValueError("持有的成分股目前均無有效賣出報價，請待行情恢復後再試。")
            mkt = ETFMarket(etf=etf, session=session, quotes=quotes, prices=prices)
        else:
            mkt = self._snapshot_etf_market(etf, bot)
            blocker = self._etf_market_blocker(mkt)
            if blocker:
                raise ValueError(f"自組 ETF {bot.symbol} 目前無法送單：{blocker}")
        offline = self._check_broker_healthy_for_order()
        if offline is not None:
            return offline
        if action == "BUY":
            evs = self._manual_etf_buy(bot, mkt, quantity, budget_usd, eff_idem)
        else:
            evs = self._manual_etf_sell(bot, mkt, quantity, sell_ratio_pct, eff_idem)
        res = next((e for e in reversed(evs) if e.get("etf_basket")), None)
        if res is None:
            raise ValueError("目前沒有可送出的成分股委託（可能資金不足、券商離線或已有在途委託），請確認後再試")
        if not (res["sent_quantity"] or res["unknown"] or res.get("queued_comp_ids")):
            why = "；".join(f"{l['symbol']}：{l['message']}" for l in res["legs"] if l.get("message"))
            raise ValueError(f"整籃委託均未送出。{why}")
        if eff_idem:
            self.db.save_idempotency_result(eff_idem, {"kind": "manual_bot", "result": res})
        return res

    def _manual_etf_buy(
        self, bot: BotConfig, mkt: ETFMarket, quantity: Optional[int], budget_usd: Optional[float], eff_idem: Optional[str]
    ) -> list[dict[str, Any]]:
        if bot.is_paused or bot.buy_paused:
            raise ValueError("機器人已暫停或停止加碼，請先恢復後再手動買進")
        if quantity is not None:
            raise ValueError("自組 ETF 機器人請以投入金額或「下一批」買進，不支援指定總股數")
        if budget_usd is None:
            tr = next(
                (t for t in bot.tranches if t.status == "waiting" and t.planned_shares > 0 and not t.etf_fired_date), None
            )
            if tr is None:
                raise ValueError("所有批次皆已買進或執行中；如需額外加碼請輸入金額")
            return self._fire_etf_tranche(bot, tr, mkt, f"手動買進第 {tr.index} 批", idempotency_key=eff_idem, raise_on_cash=True)
        settings = self.db.get_settings()
        fee_rate, min_fee = self._effective_buy_fee_rate(settings), self._etf_min_fee(settings)
        specs = self._etf_leg_specs(mkt.etf.constituents, mkt.prices, bot.slippage_limit_pct)
        legs = plan_basket_buy(
            budget_usd, specs, fee_rate, min_fee, tw_settings=settings if self.market == "TW" else None,
        )
        if any(l.planned_shares < 1 for l in legs):
            tw_settings = settings if self.market == "TW" else None
            need = round_up_budget(max(
                _leg_reserve(s, 1, fee_rate, min_fee, tw_settings) / s.weight for s in specs), self.currency)
            raise ValueError(f"加碼金額不足，每檔成分股至少須買得到 1 股；建議最低 {self._cur()}{need:,.0f}")
        gate = self._evaluate_buy_cash_gate(
            round(sum(l.est_cost_usd for l in legs), 2), force_refresh_broker=True, respect_fail_cache=False,
            symbol=bot.symbol, notify_on_block=True,
        )
        if not gate["allowed"]:
            raise ValueError(str(gate["reason"]))
        rows = self._send_etf_basket(
            bot, leg_type="manual_bot", leg_index=0, basket_id=f"ebm-{uuid.uuid4().hex[:10]}", action="BUY",
            qtys={l.symbol: l.planned_shares for l in legs}, prices=mkt.prices, note=f"自組ETF {bot.symbol}｜手動加碼", idempotency_key=eff_idem,
        )
        return [self._etf_basket_event(self.db.get_bot(bot.id) or bot, "BUY", "手動加碼", rows, title="手動加碼")]

    def _manual_etf_sell(
        self, bot: BotConfig, mkt: ETFMarket, quantity: Optional[int], sell_ratio_pct: Optional[float], eff_idem: Optional[str]
    ) -> list[dict[str, Any]]:
        if bot.total_shares <= 0:
            raise ValueError("目前持倉為 0，無法賣出")
        if quantity is not None and quantity > bot.total_shares:
            raise ValueError(f"欲賣出 {quantity} 股超過持有 {bot.total_shares} 股，禁止超賣")
        ratio = sell_ratio_pct or (quantity / bot.total_shares * 100.0 if quantity is not None else 100.0)
        if ratio >= 100.0:
            # Leaving completely: sell-only first, so nothing re-buys while the exit is still working
            bot = self._halt_bot_buys(bot, "手動全部賣出，停止加碼並撤銷在途買單")
            self.db.cancel_compensation_orders_for_bot(bot.id, "手動全部賣出，先取消排隊單")
            self._halt_etf_baskets(bot.id, "手動全部賣出")
            for o in self.db.list_open_orders():
                if o.bot_id == bot.id:
                    self._request_cancel_order(o, "手動全部賣出，先撤銷既有在途委託")
            bot = self.db.get_bot(bot.id) or bot
        rows_in = [
            (c.symbol, c.shares, self._free_etf_bot_shares(bot, c.symbol), mkt.prices[c.symbol], c.target_weight_pct)
            for c in bot.etf_constituents
            if c.shares > 0 and c.symbol in mkt.prices
        ]
        qtys = allocate_rebalancing_sell(rows_in, ratio)
        if not qtys:
            raise ValueError("目前沒有可賣股數（可能皆有在途賣單，或部位太小無法按比例切分），請稍後再試")
        label = "手動全部賣出" if ratio >= 100.0 else f"手動賣出 {ratio:g}%"
        rows = self._send_etf_basket(
            bot, leg_type="manual_bot", leg_index=0, basket_id=f"ebm-{uuid.uuid4().hex[:10]}", action="SELL", qtys=qtys,
            prices=mkt.prices, note=f"自組ETF {bot.symbol}｜{label}", idempotency_key=eff_idem,
        )
        skipped = sorted(c.symbol for c in bot.etf_constituents if c.shares and c.symbol not in mkt.prices)
        if skipped:
            label += f"。{'、'.join(skipped)} 報價無法確認，未送出賣單，請核對持股並於行情恢復後另行處理"
        return [self._etf_basket_event(self.db.get_bot(bot.id) or bot, "SELL", label, rows, title=label)]

    # ---------- Paper stress test ----------

    def find_custom_etf_by_ticker(self, ticker: str) -> Optional[CustomETF]:
        want = (ticker or "").upper().strip()
        return next((e for e in self.db.list_custom_etfs_safe()[0] if e.ticker.upper() == want), None)

    def simulate_custom_etf_nav(self, etf: CustomETF, target_nav: Optional[float]) -> Quote:
        """Paper only: scale every constituent's simulated price so the NAV lands on the target (None = clear all)."""
        syms = {c.symbol for c in etf.constituents} | {
            c.symbol for b in self._bots_of_etf(etf.id) for c in b.etf_constituents if c.shares > 0
        }
        if target_nav is None:
            for s in syms:
                self.market_data.clear_override(s)
        else:
            mkt = self._snapshot_etf_market(etf)
            if not mkt.nav_ok:
                raise ValueError(f"自組 ETF {etf.ticker} 無法模擬：{mkt.nav_reason}")
            for s in syms:
                self.market_data.set_override(s, float(self.broker.get_quote(s).price) * target_nav / mkt.nav)
        nav = self._snapshot_etf_market(etf).nav
        return Quote(
            symbol=etf.ticker, price=round(nav, 2), prev_close=round(nav, 2), change_pct=0.0, high_52w=round(nav, 2),
            low_52w=round(nav, 2), drawdown_pct=0.0, timestamp=utc_now_iso(), source="custom_etf_nav",
            is_override=target_nav is not None,
        )

    # ---------- Dashboard ----------

    def _enrich_etf_bot(self, bot: BotConfig, etf: Optional[CustomETF]) -> dict[str, Any]:
        """Dashboard row with the same keys as an ordinary bot, valued from the bot's own constituent shares."""
        orders, comps = self._etf_inflight(bot.id)
        quotes: dict[str, Quote] = {}
        rows: list[dict[str, Any]] = []
        prices: dict[str, float] = {}
        cost_fallback = stale = False
        as_of: Optional[str] = None
        paper = self._is_paper_broker()
        weights = {c.symbol: c for c in etf.constituents} if etf else {}
        known = {c.symbol for c in bot.etf_constituents}
        constituents = list(bot.etf_constituents) + [self._blank_etf_row(c) for s, c in weights.items() if s not in known]
        for c in constituents:
            q = self.broker.get_quote(c.symbol)
            quotes[c.symbol] = q
            val_q, is_stale = self._resolve_valuation_quote(c.symbol, q)
            if val_q is not None:
                prices[c.symbol] = float(val_q.price)
            if c.shares > 0:
                if val_q is None:
                    cost_fallback = True
                elif not paper:
                    stale = stale or is_stale
                    ts = str(val_q.timestamp or "").strip()
                    as_of = ts if ts and (as_of is None or ts < as_of) else as_of
            mv = round(c.shares * prices[c.symbol], 2) if c.symbol in prices else (c.total_cost_basis if c.shares else 0.0)
            pnl = round(mv - c.total_cost_basis, 2) if c.shares else 0.0
            rows.append(
                {
                    **c.model_dump(),
                    "current_price": prices.get(c.symbol),
                    "change_pct": val_q.change_pct if val_q is not None else None,
                    "quote_unavailable": val_q is None,
                    "market_value_usd": mv,
                    "unrealized_pnl_usd": pnl,
                    "unrealized_pnl_pct": round(pnl / c.total_cost_basis * 100.0, 2) if c.total_cost_basis > 0 else 0.0,
                    "free_sell_shares": self._free_etf_bot_shares(bot, c.symbol),
                    "open_orders_count": sum(1 for o in orders if o.symbol == c.symbol),
                    "queued_count": sum(1 for x in comps if x.symbol == c.symbol),
                }
            )
        value = round(sum(r["market_value_usd"] for r in rows), 2)
        for r in rows:
            r["actual_weight_pct"] = round(r["market_value_usd"] / value * 100.0, 2) if value > 0 else 0.0
            r["drift_pct"] = round(r["actual_weight_pct"] - r["target_weight_pct"], 2) if value > 0 else 0.0
        nav, nav_ok, reason, change = 0.0, False, "對應的自組 ETF 已不存在", None
        if etf is not None:
            for s in weights:
                quotes.setdefault(s, self.broker.get_quote(s))
            mkt_nav, _r, held, missing, unverified = self._evaluate_etf_virtual_nav(etf, quotes)
            nav, nav_ok = float(mkt_nav), not held
            bad = sorted(set(missing) | set(unverified))
            reason = "" if nav_ok else f"成分股 {'、'.join(bad) or '—'} 報價或拆合股尚未驗證"
            change = round(sum(c.target_weight_pct / 100.0 * float(quotes[s].change_pct or 0.0) for s, c in weights.items()), 2)
        view = bot.model_copy(deep=True)
        if nav_ok and value > 0:
            self._align_etf_avg_cost(view, nav, value)
            self._rebuild_etf_tiers(view)
            self._refresh_etf_basket_status(view)
        d = view.model_dump()
        d["etf_constituents"] = rows
        live_px = round(nav, 2) if nav_ok else None
        for t in d["tranches"]:
            trig = float(t["trigger_price"] or 0)
            t["distance_pct"] = round((nav - trig) / trig * 100.0, 2) if (live_px and trig > 0 and t["status"] != "filled") else None
        for t in d["tp_tiers"]:
            targ = float(t["target_price"] or 0)
            t["distance_pct"] = round((targ - nav) / targ * 100.0, 2) if (live_px and targ > 0 and t["status"] != "filled") else None
        cost = bot.total_cost_basis
        pnl = round(value - cost, 2) if bot.total_shares > 0 else 0.0
        high = max(bot.reference_high, bot.trailing_high_price, nav)
        d.update(
            {
                "custom_etf_name": etf.name if etf else "",
                "nav_verified": nav_ok,
                "nav_unverified_reason": reason,
                "etf_gap_count": sum(1 for c in comps if c.is_gap_fill),
                "current_price": live_px,
                "change_pct": change if nav_ok else None,
                "drawdown_from_high_pct": round((nav - high) / high * 100.0, 2) if (live_px and high > 0) else None,
                "quote_unavailable": not nav_ok,
                "is_simulated_override": any(q.is_override for q in quotes.values()) if paper else False,
                "market_value_usd": value,
                "unrealized_pnl_usd": pnl,
                "unrealized_pnl_pct": round(pnl / cost * 100.0, 2) if cost > 0 else 0.0,
                "_cost_fallback": cost_fallback,
                "_stale": stale,
                "_as_of": as_of,
            }
        )
        return d
