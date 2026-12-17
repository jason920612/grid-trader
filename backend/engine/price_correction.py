"""Apply late execution prices to the original owner and any intervening sales."""
from __future__ import annotations

import json
import uuid
from bisect import bisect_right
from dataclasses import dataclass
from datetime import datetime
from decimal import Decimal, ROUND_FLOOR

from pydantic import ValidationError

from ..database import utc_now_iso
from ..models import CashflowEntry, OrderRecord
from .calculator import (
    allocate, cents, cumulative_skim, decimal_amount, held_gross, ledger_number,
    fill_sort_key, incremental_fee, us_fee_allocations, us_fee_timeline, us_flat_minimum, us_total_fee,
)
from . import order_evidence as evidence, order_review as review, spot_replay
from .fill_accounting import (
    InconsistentFill, confirmed_chunks, corrected_chunks, excess_amounts,
    replay_owner, verify_basket_cycle, within_limit,
)


def next_fill_fee(engine, order, delta_qty, unit_price, pending_gross, extra_monthly_vol=0.0):
    """Quote the additional fee, keeping each booked execution's original monthly tier."""
    if delta_qty <= 0 or pending_gross <= 0:
        return 0.0
    qty = order.filled_quantity + delta_qty
    gross = allocate(pending_gross) + (allocate(order.notional_usd) if order.filled_quantity else 0)
    if engine.market == "TW":
        total = engine._calc_fees(
            order.action, qty, gross / qty, symbol=order.symbol, order_type=order.order_type, tif=order.tif,
            actual_order_lot="IntradayOdd" if order.quantity < 1000 else "Common",
        ).total_fees_usd
    elif not order.filled_quantity:
        return engine._calc_fees(
            order.action, delta_qty, unit_price if allocate(unit_price, delta_qty) == gross else gross / delta_qty,
            symbol=order.symbol, extra_monthly_vol_usd=extra_monthly_vol,
        ).total_fees_usd
    else:
        settings = engine.db.get_settings()
        cap = decimal_amount(settings.monthly_fee_cap_usd)
        month = engine._now_utc().strftime("%Y-%m")
        promo = _booked_promo(engine, order, settings, month)
        used = decimal_amount(engine.db.get_monthly_traded_volume_usd(month))
        used += max(decimal_amount(extra_monthly_vol), 0)
        promo += min(allocate(pending_gross), max(cap - used, 0))
        total = us_total_fee(order.action, qty, promo, gross - promo, settings)
    return incremental_fee(total, order.booked_fee_usd)


def _booked_promo(engine, order, settings, month):
    rows = engine.db.list_order_fills(order.id)
    if rows:
        history = engine.db.us_fee_rows({r["created_at"][:7] for r in rows})
        versions = review.fee_versions(history)
        return sum((eligible for r, _, eligible in us_fee_allocations(history, settings, versions=versions)
                    if r["order_id"] == order.id), Decimal(0))
    # Imported partials retain the quota available at their original date.
    original = (order.created_at or "")[:7] or month
    prior = sum(decimal_amount(r["notional_usd"]) for r in engine.db.us_fee_rows({original})
                if r["order_id"] != order.id and r["created_at"][:7] == original
                and r["created_at"] < order.created_at)
    return min(allocate(order.notional_usd), max(decimal_amount(settings.monthly_fee_cap_usd) - prior, 0))


@dataclass(frozen=True)
class PendingUsBuy:
    gross: Decimal
    local: bool
    booked: Decimal = Decimal(0)
    paid: Decimal = Decimal(0)
    promo: Decimal = Decimal(0)


def _worst_exposure(buys, cap, settings, *, rounding_bound=False):
    """Maximize (total, unconfirmed) with one shared cap and per-order minimums."""
    total = sum((b.gross for b in buys), Decimal(0))
    compete = total > cap and len(buys) > 1
    minimum = decimal_amount(settings.overflow_min_fee_usd)

    def net(b, available):
        promo = b.promo + min(b.gross, available)
        overflow = b.booked + b.gross - promo
        if rounding_bound:
            raw = (promo * decimal_amount(settings.fee_rate_pct)
                   + overflow * decimal_amount(settings.overflow_fee_rate_pct)) / 100
            # The convex envelope allows each order to round up independently.
            fee = max(raw + Decimal(".005"), Decimal(".01"), allocate(minimum))
        else:
            fee = decimal_amount(us_total_fee("BUY", 1, promo, overflow, settings))
        # Partial executions may straddle the cap on every competing order.
        if compete:
            fee = max(fee, allocate(minimum))
        return b.gross + max(fee - b.paid, 0)

    def add(state, b, amount):
        return state[0] + amount, state[1] + (amount if b.local else 0)

    base = bound = (Decimal(0), Decimal(0))
    prefer_promo = settings.fee_rate_pct > settings.overflow_fee_rate_pct
    if not compete or not cap or settings.fee_rate_pct == settings.overflow_fee_rate_pct:
        for b in buys:
            base = add(base, b, net(b, cap))
            cap = max(0, cap - b.gross)
        return base

    # Each permutation consists of fully promotional buys, one crossing buy and
    # an overflow suffix. Constant-fee buys can absorb quota at no extra cost.
    flexible = Decimal(0)
    variable = []
    for b in buys:
        full, none = net(b, b.gross), net(b, 0)
        base = add(base, b, none)
        bound = add(bound, b, max(full, none))
        if full == none:
            flexible += b.gross
        else:
            variable.append((b, full, none))
    quota = min(cap, total - flexible) if prefer_promo else max(0, cap - flexible)
    if not variable or not quota:
        return base

    best = (Decimal(0), Decimal(0))
    work = 0
    for crossing, _, overflow in variable:
        states = {Decimal(0): base}
        for b, full, none in variable:
            if b is crossing:
                continue
            # Keep just the best exposure for each reachable amount of used quota.
            work += len(states)
            if work > 200_000:
                return bound  # Independent ceilings remain safe for very fragmented books.
            for used, cost in list(states.items()):
                nxt = used + b.gross
                if nxt <= quota:
                    choice = add(cost, b, full - none)
                    states[nxt] = max(states.get(nxt, choice), choice)
        for used, cost in states.items():
            if quota - used <= crossing.gross:
                best = max(best, add(cost, crossing, net(crossing, quota - used) - overflow))
    if rounding_bound:
        return tuple(x.quantize(Decimal(".01"), rounding=ROUND_FLOOR) for x in best)
    if len(variable) > 1:
        # With multiple crossing orders, the exact rounded objective is not
        # convex. Maximize its continuous upper bound over the same vertices.
        ceiling = _worst_exposure(buys, cap, settings, rounding_bound=True)
        best = max(best, min(bound, ceiling))
    return best


class UsBuyBook:
    """A quote against one snapshot. Adding an order can also change outstanding fees."""

    def __init__(self, engine, pending, budget_volume):
        self.settings = settings = engine.db.get_settings()
        month = engine._now_utc().strftime("%Y-%m")
        used = decimal_amount(engine.db.get_monthly_traded_volume_usd(month))
        if settings.fee_rate_pct <= settings.overflow_fee_rate_pct:
            used += allocate(budget_volume)
        self.cap = max(0, decimal_amount(settings.monthly_fee_cap_usd) - used)
        self.buys = []
        for order, gross, local in pending:
            if gross <= 0:
                continue
            if order and order.filled_quantity:
                self.buys.append(PendingUsBuy(
                    allocate(gross), local, allocate(order.notional_usd), allocate(order.booked_fee_usd),
                    _booked_promo(engine, order, settings, month)))
            else:
                self.buys.append(PendingUsBuy(allocate(gross), local))
        self.total, self.local = _worst_exposure(self.buys, self.cap, settings)

    def incremental(self, gross):
        if gross <= 0:
            return 0.0
        candidate = PendingUsBuy(allocate(gross), True)
        after, _ = _worst_exposure([*self.buys, candidate], self.cap, self.settings)
        return cents(after, -self.total)

    def displaced_fees(self, budget):
        remaining = max(0, self.cap - allocate(budget))
        after, _ = _worst_exposure(self.buys, remaining, self.settings)
        return max(0, cents(after, -self.total))


def _protected_fee(order):
    if order.fee_manually_verified:
        return True
    if not order.manual_fill_snapshot_json:
        return False
    try:
        snap = json.loads(order.manual_fill_snapshot_json)
    except ValueError:
        return True
    return not isinstance(snap, dict) or snap.get("fee_only_manual", False) is not False


class PriceCorrectionMixin:
    def _quarantine_fill(self, order: OrderRecord, reason: str, update=None, *, missing_fill_time=False) -> dict:
        with self.db.atomic():
            row = self.db.get_order_by_id(order.id) or order
            now = utc_now_iso()
            if (update is not None and self._owns_broker_account(update, row)
                    and evidence.owns(row, update, require_day=update.sdk_report, fallback_day=self._order_et_date(row))
                    and evidence.matching_deal_session(row, update, self._order_et_date(row))):
                u = update
                row.pricing_requires_deals |= order.pricing_requires_deals
                price = ((u.price_conflict and not (u.deal_conflict or u.identity_conflict or u.deal_data_anomaly))
                         or self.db.get_kv("price_conflict:" + row.id) == "corroboration")
                cancel = u.unverified_cancel or u.cancel_evidence_conflict or (
                    evidence.cancelling(row) and not price)
                evidence.remember_quantity(self.db, row, u, fallback_day=self._order_et_date(row))
                if cancel:
                    self.db.set_kv("unverified_cancel:" + row.id, now)
                    if evidence.cancelling(row) and not row.next_cancel_retry_at:
                        row.next_cancel_retry_at = now
                if price or u.cancel_evidence_conflict:
                    row.tentative_fill_price = True
                    self.db.set_kv("price_conflict:" + row.id, "corroboration" if price else "cancel_evidence")
                if price:
                    row.review_kind = "price_conflict"
                elif cancel or self.db.get_kv("unverified_cancel:" + row.id):
                    row.review_kind = "cancel_unverified"
                elif u.deal_data_anomaly:
                    row.review_kind = "deal_anomaly"
                if row.pricing_requires_deals or row.tentative_fill_price or u.deal_conflict:
                    self.db.set_kv("deals_gross_pending:" + row.id, now)
            if update is not None and update.identity_conflict:
                self.db.set_kv("identity_conflict:" + row.id, now)
            changed = row.status != "needs_review" or reason not in row.note
            if changed:
                row.status = "needs_review"
                row.updated_at = now
                row.note += f" | {reason}"
                self._set_bot_leg_status(row, "unknown")
            self.db.save_order(row)
            key = "evidence_pending:" + row.id
            if missing_fill_time or self.db.get_kv(key) == "us_fill_timestamps":
                self.db.set_kv(key, "us_fill_timestamps")
            else:
                self.db.set_kv(key, row.updated_at or now)
        event = {"event": "order_needs_review", "order": row.model_dump(), "reason": reason,
                 "cancel_unverified": row.review_kind == "cancel_unverified",
                 "auto_reconcile": bool(update and not update.identity_conflict and
                                        (update.price_conflict or update.deal_conflict or update.unverified_cancel))}
        if changed:
            self._emit("order_needs_review", event)
        return event

    def _verified_after_cancel_anomaly(self, order, upd):
        day = self._order_et_date(order)
        return (order.review_kind == "cancel_unverified" and not evidence.cancelling(order)
                and not self.is_kill_switch_active() and evidence.working(upd)
                and self._owns_broker_account(upd, order)
                and evidence.owns(order, upd, require_day=True, fallback_day=day)
                and evidence.matching_deal_session(order, upd, day)
                and not (order.tentative_fill_price or order.pricing_requires_deals or upd.price_is_tentative
                         or upd.avg_price_is_fallback or upd.unpriced_deals_present or order.manual_fill_reversed
                         or self.db.get_kv("identity_conflict:" + order.id)
                         or self.db.get_kv("price_conflict:" + order.id))
                and upd.cancel_quantity in (None, 0)
                and upd.filled_qty >= evidence.quantity_floor(self.db, order))

    def _recover_verified_order(self, order, upd):
        """Release a reviewed order only on a coherent, non-regressing broker observation."""
        deal_lock = order.pricing_requires_deals or order.review_kind == "deal_anomaly"
        if deal_lock and not (
            upd.price_corroborated and evidence.proven(upd, require_deals=True)
            and evidence.owns(order, upd, require_day=True, fallback_day=self._order_et_date(order))
            and evidence.quantity_floor(self.db, order) <= upd.filled_qty
            and upd.avg_fill_price == order.fill_price
            and cents(upd.exact_cum_gross or allocate(upd.exact_avg_fill_price, upd.filled_qty)) == order.notional_usd
            and (upd.exact_cum_value is None or ledger_number(upd.exact_cum_value) == order.cum_filled_value_usd)
        ):
            return None
        if (order.status not in ("needs_review", "unknown", "pending_submit") and not deal_lock
                or order.status in ("cancelled", "rejected", "expired")
                or not evidence.owns(order, upd, require_day=not self._is_paper_broker(),
                                     fallback_day=self._order_et_date(order))
                or order.last_fractional_qty or order.manual_fill_reversed
                or order.tentative_fill_price or upd.price_is_tentative
                or upd.filled_qty != order.filled_quantity or upd.unverified_cancel or upd.has_fractional_fill
                or (upd.filled_qty and not upd.avg_fill_price)):
            return None
        complete = order.filled_quantity == order.quantity and upd.status in ("filled", "cancelled", "rejected")
        if not complete and (not evidence.working(upd) or (not deal_lock and (
                self.db.get_kv("unverified_cancel:" + order.id) or order.review_kind == "cancel_unverified")
                and not self._verified_after_cancel_anomaly(order, upd))):
            return None
        previous = order.status
        kill = self.is_kill_switch_active()
        with self.db.atomic():
            order.pricing_requires_deals = False
            if complete:
                order.status = "filled"
            elif evidence.cancelling(order) or kill:
                order.user_cancel_requested |= kill
                order.status = "cancel_pending"
                order.next_cancel_retry_at = order.next_cancel_retry_at or utc_now_iso()
                order.note += " | 券商 API 重新確認委託仍在掛單中，已立即切回撤單中自動補撤"
            else:
                order.status = "partially_filled" if order.filled_quantity else "submitted"
                order.note += " | 券商 API 重新確認委託仍在掛單中，已自動恢復狀態"
            order.review_kind = None
            for prefix in evidence.EVIDENCE_KEYS:
                self.db.delete_kv(prefix + order.id)
            self.db.save_order(order)
            self._resolve_deferred_t1(order)
            leg = "submitted" if order.status == "partially_filled" else order.status
            self._set_bot_leg_status(order, leg, staged_order_id=order.broker_order_id)
        event = {"event": "order_reconciled", "previous_status": previous, "order": order.model_dump(),
                 "reason": f"券商 API 已重新確認委託 {order.symbol} ({order.broker_order_id}) 仍在掛單中，已自動解除異常鎖定"
                 if not complete else "券商 API 已重新確認成交，已自動解除異常鎖定"}
        self._emit("order_reconciled", event)
        return event

    def _materialize_opening_fill(self, order: OrderRecord) -> None:
        if not order.legacy_without_fills or not order.filled_quantity:
            return
        if not self.db.list_order_fills(order.id):
            qty = order.filled_quantity
            implied = allocate(order.fill_price or 0, qty, 1, 4)
            cumulative = allocate(order.cum_filled_value_usd or implied, places=4)
            if (implied <= 0 or abs(cumulative - implied) > Decimal((qty + 1) // 2) / 10000
                    or abs(cumulative - allocate(order.notional_usd)) > Decimal("0.005")):
                raise InconsistentFill("舊版成交缺少可核實的期初明細，請核對本機帳務。")
            order.cum_filled_value_usd = float(cumulative)
            self.db.require_new_order_fill(
                order.id, order.broker_order_id, order.symbol, order.action, qty, qty,
                order.fill_price, order.notional_usd, order.booked_fee_usd, order.created_at,
                time_verified=False,
            )
        order.legacy_without_fills = False
        self.db.save_order(order)

    def _correct_sale_profit(self, order, bot, pools, realized, *, related=False, capture=None):
        """Apply each sale's own cumulative skim, including signed ETF basket contributions."""
        if not realized:
            return 0
        pre_r, pre_s = order.booked_realized_profit_usd, order.booked_skimmed_profit_usd
        if bot.custom_etf_id:
            skim = self._etf_skim_delta(bot, order, realized, pools.skimmed_cash_pool_usd)
        else:
            _, skim = cumulative_skim(order, bot, pools, realized)
        order.booked_realized_profit_usd = cents(pre_r, realized)
        order.booked_skimmed_profit_usd = cents(pre_s, skim)
        bot.skimmed_profit_usd = cents(bot.skimmed_profit_usd, skim)
        pools.skimmed_cash_pool_usd = cents(pools.skimmed_cash_pool_usd, skim)
        if related:
            review.capture_sale(self.db, capture, order, pre_r, pre_s)
            self.db.save_order(order)
        return skim

    def _reprice_sales(self, order, bot, pools, sales, capture):
        skim = 0
        for oid, delta in sales.items():
            sale = order if oid == order.id else self.db.get_order_by_id(oid)
            if (not sale or sale.bot_id != order.bot_id or sale.action != "SELL"
                    or sale.symbol != order.symbol or (sale is not order and not self.db.booked_fills_match(sale))):
                raise InconsistentFill("無法核對歷史賣單，請核對持倉成本。")
            if bot:
                skim = cents(skim, self._correct_sale_profit(
                    sale, bot, pools, delta, related=sale is not order, capture=capture))
            else:
                previous = sale.booked_realized_profit_usd
                sale.booked_realized_profit_usd = cents(previous, delta)
                if sale is not order:
                    review.capture_sale(self.db, capture, sale, previous, sale.booked_skimmed_profit_usd)
                    self.db.save_order(sale)
        return skim

    def _check_sale_cycle(self, order, bot, pending_qty=0, closing_fill=None):
        """Use per-symbol replay for cost, but require flatness across the entire WideGrid."""
        if not (bot and bot.auto_reset_cycle and bot.strategy_type == "wide_grid"):
            return False
        if not bot.custom_etf_id:
            return True
        same_cycle = order.cycle_count in (None, bot.cycle_count)
        ending = {c.symbol: c.shares if same_cycle else 0 for c in bot.etf_constituents}
        ending[order.symbol] -= pending_qty
        return verify_basket_cycle(self.db.owner_fills_chronological(order, basket=True), ending,
                                   closing_fill=closing_fill)

    def _prepare_late_sale(self, order, parent, delta_qty, capture):
        """Validate both streams before the new sale can move cash or trigger an exit."""
        bot = None if order.leg_type == "custom_etf" else parent
        basket = bool(bot and bot.custom_etf_id)
        if bot:
            owner = self._etf_bot_row(bot, order.symbol) if basket else bot
        else:
            owner = next((c for c in parent.constituents if c.symbol == order.symbol), None)
        if owner is None:
            raise InconsistentFill("無法核對歷史賣出的持股歸屬。")
        held = owner.total_shares if owner is bot else owner.shares
        original = self.db.list_order_fills(order.id)
        cycle = self._check_sale_cycle(order, bot, delta_qty, original[-1]["id"])
        split = replay_owner(
            order, held - delta_qty, self.db.owner_fills_chronological(order), original,
            self.db.get_kv(spot_replay.owner_checkpoint(order, bot)), appended_id=original[-1]["id"],
            expected_position=(held_gross(owner, held), allocate(owner.total_cost_basis)),
            reset_on_flat=cycle is True, average_places=4 if basket else 2,
        )
        if basket and cycle:
            split.next_cycle_orders = cycle
        if not split.sales:
            return split
        pools = self.db.get_pools()
        skim = self._reprice_sales(order, bot, pools, split.sales, capture)
        if bot:
            bot.realized_profit_usd = cents(bot.realized_profit_usd, split.realized)
        else:
            parent.realized_pnl_usd = cents(parent.realized_pnl_usd, split.realized)
        if owner is not bot:
            owner.realized_pnl_usd = cents(owner.realized_pnl_usd, split.realized)
        pools.broker_cash_usd = cents(pools.broker_cash_usd, -skim)
        self.db.save_pools(pools)
        self.db.save_ledger_entry(CashflowEntry(
            id=f"cf-{uuid.uuid4().hex[:8]}", bot_id=order.bot_id,
            bot_name=bot.name if bot else f"自組ETF {parent.ticker}", symbol=order.symbol,
            cycle_count=order.cycle_count or 1, tier_label="遲到賣出成交時序校正", shares_sold=0,
            avg_cost=0, sell_price=order.fill_price, gross_proceeds_usd=0, fee_usd=0,
            realized_profit_usd=split.realized, principal_returned_usd=0, profit_skimmed_usd=skim,
            profit_compounded_usd=cents(split.realized, -skim), created_at=utc_now_iso(),
        ))
        return split

    def _us_fill_plan(self, order, created_at, quantity, gross, deal_seq):
        rows = list(self.db.us_fee_rows({created_at[:7]} | {
            f["created_at"][:7] for f in self.db.list_order_fills(order.id)
        }))
        # us_fee_rows already orders ties by rowid. The pending row follows existing ties.
        pending = dict(id="pending", order_id=order.id, created_at=created_at, action=order.action,
                       delta_qty=quantity, notional_usd=gross, deal_seq=deal_seq)
        at = bisect_right(rows, fill_sort_key(pending), key=fill_sort_key)
        settings = self.db.get_settings()
        versions = review.fee_versions(rows)
        before = us_fee_timeline(rows, settings, versions=versions) if at < len(rows) else None
        rows.insert(at, pending)
        after = us_fee_timeline(rows, settings, versions=versions)
        total, slices = after[order.id]
        reallocate = slices if us_flat_minimum(order.action, settings) and not _protected_fee(order) else None
        return (total, reallocate), (before, after) if before is not None else None

    def _note_us_fee_review(self, oid, source, before, after):
        old_fee, old_slices = before
        new_fee, new_slices = after
        booked = {r["id"]: cents(r["fee_usd"]) for r in self.db.list_order_fills(oid)}
        key = "us_fee_review:" + oid
        event = dict(event="us_fee_needs_review", order_id=oid, source_order_id=source,
                     old_fee=cents(old_fee), new_fee=cents(new_fee),
                     booked_per_fill=booked or {k: cents(v) for k, v in old_slices.items()},
                     expected_per_fill={k: cents(v) for k, v in new_slices.items()},
                     reason="補登成交後手續費改變，原委託無法自動調整，請核對帳款。")
        payload = json.dumps(event, ensure_ascii=False)
        if self.db.get_kv(key) != payload:
            self.db.set_kv(key, payload)
            self._emit(event["event"], event)

    def _cascade_us_fees(self, source, before, after, *, snapshot=None):
        # Compare two schedules at identical rates. Leave unrelated and manually priced fees intact.
        for oid, (fee, slices) in after.items():
            if oid == source or oid not in before or before[oid] == (fee, slices):
                continue
            try:
                other = self.db.get_order_by_id(oid)
            except ValidationError:
                other = None
            if (not other or other.manual_fill_reversed or _protected_fee(other) or not other.fill_price
                    or not self.db.booked_fills_match(other)):
                self._note_us_fee_review(oid, source, before[oid], after[oid])
                continue
            # Incomplete historical attribution must not undo a verified correction elsewhere.
            # Database failures still propagate to the enclosing transaction.
            with self.db.atomic() as conn:
                conn.execute("SAVEPOINT downstream_fee")
                try:
                    if snapshot is not None:
                        prior = review.fee_state(self.db, other)
                        ledger_start = conn.execute("SELECT COALESCE(MAX(rowid),0) FROM cashflow_ledger").fetchone()[0]
                    changes = {}
                    self._apply_tentative_price_correction(
                        other, other.fill_price, fee_override=fee, fee_only=True, slice_fees=slices, capture=changes,
                    )
                    if snapshot is not None:
                        review.record_downstream(self.db, conn, snapshot, prior, other, changes, ledger_start)
                except InconsistentFill:
                    conn.execute("ROLLBACK TO downstream_fee")
                    if snapshot is not None:
                        raise
                    self._note_us_fee_review(oid, source, before[oid], after[oid])
                finally:
                    conn.execute("RELEASE downstream_fee")

    def _apply_tentative_price_correction(
        self, order: OrderRecord, confirmed_avg_p: float, *, fee_override=None, fee_only=False,
        exact_value=None, exact_gross=None, capture=None, slice_fees=None, deals=(), appended_id=None,
    ) -> dict:
        """Update execution rows, inventory, sales and cash as one accounting transaction."""
        with self.db.atomic():
            qty = order.filled_quantity
            if (qty <= 0 or not self.db.booked_fills_match(order)
                    or (not fee_only and not within_limit(order, confirmed_avg_p, qty, exact_value, exact_gross))):
                raise InconsistentFill("成交明細與原限價或帳本不符，請核對成交與費用。")
            old_price = order.fill_price or order.limit_price
            price = old_price if fee_only else ledger_number(confirmed_avg_p)
            value = order.cum_filled_value_usd if fee_only else ledger_number(exact_value or allocate(price, qty, 1, 4))
            gross = order.notional_usd if fee_only else cents(exact_gross or value)
            self._materialize_opening_fill(order)
            original = self.db.list_order_fills(order.id)
            schedule = confirmed = None
            prefix = self.db.get_kv("confirmed_fill_prefix:" + order.id)
            prefix_value = self.db.get_kv("confirmed_fill_value:" + order.id)
            if deals and not fee_only:
                confirmed = confirmed_chunks(order, original, deals, value, gross, prefix, prefix_value)
                if len(deals) > 1 and all(evidence.deal_time(d) for d in deals):
                    # A single tentative row can span several exchange executions. Preserve
                    # their boundaries even if the intervening sale has not arrived yet.
                    cuts = set()
                    running = Decimal(0)
                    for deal in evidence.ordered_deals(order, deals)[:-1]:
                        running += decimal_amount(deal.quantity)
                        if running == int(running):
                            cuts.add(int(running))
                    if cuts.difference(r["cum_filled_qty"] for r in original):
                        original = self.db.split_tentative_fills(order.id, original, cuts)
                        confirmed = confirmed_chunks(order, original, deals, value, gross, prefix, prefix_value)
            if self.market == "US" and not fee_only:
                months = {r["created_at"][:7] for r in original}
                if confirmed:
                    months.update(stamp[:7] for deal in deals if (stamp := evidence.deal_time(deal)))
                history = self.db.us_fee_rows(months)
                settings = self.db.get_settings()
                versions = review.fee_versions(history)
                before = us_fee_timeline(history, settings, versions=versions)
                if confirmed:
                    # Re-sort from insertion order after replacing both time and sequence.
                    revised = [{**r, **confirmed.get(r["id"], {})} for r in history]
                    revised.sort(key=lambda r: r["seq"])
                    after = us_fee_timeline(revised, settings, versions=versions)
                else:
                    revised = {r["id"]: amount for r, _, amount, _ in corrected_chunks(
                        original, price, gross, order.booked_fee_usd, fee_only=False, order=order, cumulative=value,
                        prefix=prefix, prefix_value=prefix_value,
                    )}
                    after = us_fee_timeline(history, settings, revised, versions=versions)
                if fee_override is None and not _protected_fee(order):
                    fee_override, slice_fees = after[order.id]
                schedule = before, after
            if fee_override is None and _protected_fee(order):
                fee_override = order.booked_fee_usd
                slice_fees = {r["id"]: r["fee_usd"] for r in original}
            if fee_override is None:
                lot = ("IntradayOdd" if order.quantity < 1000 else "Common") if self.market == "TW" else None
                fee_override = self._calc_fees(
                    order.action, qty, gross / qty, exclude_order_id=order.id, symbol=order.symbol,
                    order_type=order.order_type, tif=order.tif, actual_order_lot=lot,
                ).total_fees_usd
            fee = cents(fee_override)
            gross_diff = cents(gross, -order.notional_usd)
            fee_diff = cents(fee, -order.booked_fee_usd)
            buy = order.action == "BUY"
            cash = cents(-gross_diff if buy else gross_diff, -fee_diff)
            now = utc_now_iso()
            label = f"明細均價校正({self._cur()}{old_price:.4f}→{self._cur()}{price:.4f})"
            if fee_only:
                label = "美股月累計費率校正" if slice_fees is not None else "人工修正手續費"
            if appended_id is None:
                self.db.adjust_order_fills_for_price_correction(
                    order.id, price, gross, fee, fee_only=fee_only, order=order, cumulative=value, slice_fees=slice_fees,
                    confirmed=confirmed,
                )
            else:
                label = "遲到買進成交時序校正"
            pools = self.db.get_pools()
            # The broker settles the whole execution. Only attributable earnings can be skimmed.
            pools.broker_cash_usd = cents(pools.broker_cash_usd, cash)
            if not buy:
                excess_gross = excess_fee = Decimal(0)
                for old, new in zip(original, self.db.list_order_fills(order.id), strict=True):
                    if not old["excess_qty"]:
                        continue
                    parts = (old["excess_qty"], old["delta_qty"])
                    g0, f0 = excess_amounts(old["notional_usd"], old["fee_usd"], *parts)
                    g1, f1 = excess_amounts(new["notional_usd"], new["fee_usd"], *parts)
                    excess_gross += g1 - g0
                    excess_fee += f1 - f0
                if excess_gross or excess_fee:
                    gross_diff = cents(gross_diff, -excess_gross)
                    fee_diff = cents(fee_diff, -excess_fee)
                    self.db.save_ledger_entry(CashflowEntry(
                        id=f"cf-{uuid.uuid4().hex[:8]}", bot_id=order.bot_id or "spot",
                        bot_name=order.bot_name or "手動現股交易", symbol=order.symbol, cycle_count=order.cycle_count or 1,
                        tier_label="超額賣出校正", shares_sold=0, avg_cost=0, sell_price=price,
                        gross_proceeds_usd=excess_gross, fee_usd=excess_fee,
                        principal_returned_usd=excess_gross - excess_fee, realized_profit_usd=0,
                        profit_skimmed_usd=0, profit_compounded_usd=0, created_at=now,
                    ))

            custom = order.leg_type == "custom_etf" and bool(order.bot_id)
            spot = not order.bot_id or order.leg_type == "spot"
            bot = None if spot or custom else self.db.get_bot_checked(order.bot_id)
            etf = self.db.get_custom_etf_checked(order.bot_id) if custom else None
            basket = bool(bot and bot.custom_etf_id)
            same_cycle = not bot or order.cycle_count in (None, bot.cycle_count)
            checkpoint = None
            if bot:
                owner = self._etf_bot_row(bot, order.symbol) if basket else bot
                old_basis = bot.total_cost_basis
                checkpoint = self.db.get_kv(spot_replay.owner_checkpoint(order, bot))
            elif etf:
                checkpoint = self.db.get_kv(spot_replay.owner_checkpoint(order))
                owner = next((c for c in etf.constituents if c.symbol == order.symbol), None)
            else:
                owner = self.db.get_manual_position(order.symbol)
                checkpoint = self.db.get_kv("manual_transfer_ckpt:" + order.symbol)

            if bot or etf:
                parent = bot or etf
                parent.fees_paid_usd = cents(parent.fees_paid_usd, fee_diff)
                if owner is not None and owner is not parent:
                    owner.fees_paid_usd = cents(owner.fees_paid_usd, fee_diff)

            skim = 0
            realized = cents(gross_diff, -fee_diff)
            cf_gross, cf_fee = gross_diff, fee_diff
            moved = (not spot and confirmed and any(
                (row["created_at"], row["deal_seq"]) !=
                (confirmed[row["id"]]["created_at"], confirmed[row["id"]]["deal_seq"])
                for row in original))
            moved_sale = not buy and moved
            if moved and buy and bot and (order.cycle_count or 1) > 1:
                last = self.db.prev_cycle_last_sell_key(order)
                if last and any(key <= last for key in self.db.cycle_execution_keys(order)):
                    raise InconsistentFill("正式買進成交未晚於上一輪清倉，已保留原帳款待核對。")
            if spot:
                spot_replay.replay(self.db, order, capture=capture)
            elif buy or moved_sale:
                held = (bot.total_shares if bot and not basket else owner.shares if owner else 0) if same_cycle else 0
                closed_cycle = (bot and bot.strategy_type == "wide_grid" and order.cycle_count is not None
                                and order.cycle_count < bot.cycle_count)
                if moved_sale and (owner is None or not (same_cycle or closed_cycle)):
                    raise InconsistentFill("歷史賣出的持倉或輪次已變更，無法自動調整成交時序。")
                if moved_sale and closed_cycle:
                    first = self.db.next_cycle_first_ts(order)
                    if first and any(key >= first for key in self.db.cycle_execution_keys(order)):
                        raise InconsistentFill("正式賣出成交時間晚於下一輪首次買進，已保留原帳款待核對。")
                split = replay_owner(
                    order, held, self.db.owner_fills_chronological(order), original, checkpoint,
                    appended_id=appended_id, average_places=4 if basket else 2,
                    expected_position=((held_gross(owner, held), allocate(owner.total_cost_basis))
                                       if same_cycle else (0, 0)) if moved_sale else None,
                    reset_on_flat=bool(moved_sale and self._check_sale_cycle(order, bot)),
                )
                if held:
                    if moved_sale:
                        split.apply_remaining(owner)
                    else:
                        principal = (split.exact_gross if split.exact_gross is not None
                                     else held_gross(owner, held) + split.gross_delta)
                        owner.pure_cost = cents(principal)
                        owner.total_cost_basis = cents(owner.total_cost_basis, split.basis_delta)
                        if not fee_only or appended_id:
                            owner.avg_cost = max(0.01, ledger_number(principal, 1, held, 4 if basket else 2))
                    if basket:
                        self._refresh_corrected_etf_cost(bot, old_basis, fee_only and not appended_id)
                    elif bot and bot.strategy_type == "wide_grid":
                        self._refresh_cost_tiers(bot)
                if moved_sale:
                    split.sales[order.id] = split.sales.get(order.id, Decimal(0)) + allocate(realized)
                else:
                    cf_gross = cents(split.gross_delta, -gross_diff)
                    cf_fee = cents(fee_diff, -split.fee_delta)
                realized = split.realized
                if bot or etf:
                    skim = self._reprice_sales(order, bot, pools, split.sales, capture)
            elif bot:
                skim = self._correct_sale_profit(order, bot, pools, realized)

            pools.broker_cash_usd = cents(pools.broker_cash_usd, -skim)
            if bot:
                bot.realized_profit_usd = cents(bot.realized_profit_usd, realized)
                if basket:
                    owner.realized_pnl_usd = cents(owner.realized_pnl_usd, realized)
                self.db.save_bot(bot)
            elif custom:
                if not (buy or moved_sale) or not etf:
                    order.booked_realized_profit_usd = cents(order.booked_realized_profit_usd, realized)
                if etf:
                    if owner:
                        owner.realized_pnl_usd = cents(owner.realized_pnl_usd, realized)
                    etf.realized_pnl_usd = cents(etf.realized_pnl_usd, realized)
                    self.db.save_custom_etf(etf)
                else:
                    if buy and owner:
                        self.db.save_manual_position(owner)
                    self.db.add_archived_custom_etf_realized_pnl_usd(realized)
            if (bot or custom) and (not buy or realized or skim):
                name = bot.name if bot else f"自組ETF {etf.ticker}" if etf else order.bot_name or "已刪除自組ETF"
                self.db.save_ledger_entry(CashflowEntry(
                    id=f"cf-{uuid.uuid4().hex[:8]}", bot_id=order.bot_id, bot_name=name, symbol=order.symbol,
                    cycle_count=order.cycle_count or (bot.cycle_count if bot else 1),
                    tier_label=label + ("（已實現成本分攤）" if buy else ""), shares_sold=0,
                    avg_cost=0, sell_price=price, gross_proceeds_usd=cf_gross, fee_usd=cf_fee,
                    realized_profit_usd=realized, principal_returned_usd=0, profit_skimmed_usd=skim,
                    profit_compounded_usd=cents(realized, -skim), created_at=now,
                ))
            if not fee_only:
                order.fill_price = price
                if confirmed and all(evidence.deal_time(d) for d in deals):
                    self.db.delete_kv("unverified_fill_time:" + order.id)
                order.tentative_fill_price = order.pricing_requires_deals = False
                order.review_kind = None
                self.db.delete_kv("price_conflict:" + order.id)
                self.db.delete_kv("deals_gross_pending:" + order.id)
                self.db.delete_kv("confirmed_fill_prefix:" + order.id)
                self.db.delete_kv("confirmed_fill_value:" + order.id)
            order.cum_filled_value_usd = value
            order.notional_usd = gross
            order.fee_usd = order.booked_fee_usd = fee
            order.updated_at = now
            order.note += " | " + label
            self.db.save_order(order)
            self.db.save_pools(pools)
            if schedule:
                if capture is not None and capture.get("manual_review"):
                    capture["fee_schedule"] = schedule
                else:
                    self._cascade_us_fees(order.id, *schedule)
        event = {"event": "order_price_corrected", "order": order.model_dump(),
                 "old_price": old_price, "new_price": price, "cash_delta_usd": cash}
        if fee_only:
            event["fee_only"] = True
        if capture is None:
            self._emit("order_price_corrected", event)
        return event
