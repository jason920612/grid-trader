"""Exact execution bounds, sale allocation and moving-average cost replay."""
from __future__ import annotations

import json
from datetime import datetime
from dataclasses import dataclass, field
from decimal import Decimal, InvalidOperation

from ..models import OrderRecord, ledger_raw
from .calculator import allocate, cents, decimal_amount, fill_sort_key, ledger_number, raw_sequence


class InconsistentFill(ValueError):
    """A correction cannot be proven from the original execution ledger."""


def within_limit(order: OrderRecord, price, qty: int, value=None, gross=None) -> bool:
    if any(not decimal_amount(v).is_finite() or decimal_amount(v) <= 0
           for v in (price, value, gross) if v is not None):
        return False
    if order.order_type != "LMT" or order.limit_price <= 0:
        return True
    limit = decimal_amount(order.limit_price)

    def allowed(amount, bound):
        return amount <= bound if order.action == "BUY" else amount >= bound

    return (allowed(decimal_amount(price), limit)
            and (value is None or allowed(decimal_amount(value), limit * qty))
            and (gross is None or allowed(decimal_amount(gross), allocate(limit, qty))))


def _confirmed_totals(rows, prefix, prefix_value):
    if not prefix.isdecimal() or int(prefix) <= 0 or int(prefix) not in {r["cum_filled_qty"] for r in rows}:
        raise InconsistentFill("原已確認成交股數與明細不符，未更動帳款。")
    locked = int(prefix)
    confirmed = [r for r in rows if r["cum_filled_qty"] <= locked]
    value = sum(allocate(r["fill_price"], r["delta_qty"], 1, 4) for r in confirmed)
    gross = sum(allocate(r["notional_usd"]) for r in confirmed)
    fee = sum(allocate(r["fee_usd"]) for r in confirmed)
    # A display price multiplied by hundreds of shares can drift by more than a cent.
    # Keep the exact cumulative value from the last fully priced poll, even after a restart.
    if prefix_value is not None:
        try:
            saved = decimal_amount(prefix_value)
            if (not saved.is_finite() or saved <= 0 or saved != allocate(saved, places=4)
                    or abs(saved - gross) > Decimal(".005")
                    or abs(saved - value) > Decimal(locked).scaleb(-4)):
                raise InconsistentFill("原已確認成交金額與明細不符，未更動帳款。")
            value = saved
        except InvalidOperation as exc:
            raise InconsistentFill("原已確認成交金額格式異常，未更動帳款。") from exc
    return locked, value, gross, fee


def prior_fill_targets(order, rows, prefix, qty, cumulative, gross, *, prefix_value=None):
    """An official average with more shares confirms the earlier tentative chunks first."""
    prior = order.filled_quantity
    if prefix is None:
        value = allocate(cumulative, prior, qty, 4)
        return value, cents(value)
    locked, base, booked, _ = _confirmed_totals(rows, prefix, prefix_value)
    shares = qty - locked
    suffix = cumulative - base
    if locked >= prior or not within_limit(order, allocate(suffix, 1, shares, 4), shares, suffix):
        raise InconsistentFill("扣除已確認成交後，剩餘金額或成交價不符合原委託，請核對券商明細。")
    return (base + allocate(suffix, prior - locked, shares, 4),
            cents(booked, allocate(decimal_amount(gross) - booked, prior - locked, shares)))


def confirmed_chunks(order, rows, deals, value, gross, prefix=None, prefix_value=None):
    """Integrate the broker stream over each durable [previous, cumulative) share interval."""
    from .order_evidence import deal_time, ordered_deals

    error = "正式逐筆成交與已入帳股數、金額或成交時間不符，請核對明細。"
    locked = _confirmed_totals(rows, prefix, prefix_value) if prefix is not None else None
    stream = iter(ordered_deals(order, deals))
    result = {}
    remaining = consumed = 0
    running = Decimal(0)
    for row in rows:
        start = running
        needed = row["delta_qty"]
        while needed:
            if not remaining:
                deal = next(stream, None)
                if not deal:
                    raise InconsistentFill(error)
                remaining = decimal_amount(deal.quantity)
                price = decimal_amount(deal.price)
                if (not remaining.is_finite() or remaining <= 0
                        or (order.broker_type.startswith("shioaji_tw") and remaining != int(remaining))
                        or not within_limit(order, price, 1)):
                    raise InconsistentFill(error)
            stamp = deal_time(deal)
            seq = raw_sequence(deal.seq)
            take = min(remaining, needed)
            running += price * take
            consumed += take
            remaining -= take
            needed -= take
        amount = cents(allocate(running) - allocate(start))
        if consumed != row["cum_filled_qty"] or amount <= 0:
            raise InconsistentFill(error)
        if locked and consumed <= locked[0]:
            if (amount != row["notional_usd"] or
                    (consumed == locked[0] and allocate(running, places=4) != locked[1])):
                raise InconsistentFill(error)
        result[row["id"]] = dict(
            notional_usd=amount, fill_price=float(allocate(running - start, 1, row["delta_qty"], 4)),
            created_at=stamp or row["created_at"], deal_seq=seq,
        )
    if (remaining or next(stream, None) is not None
            or allocate(running) != allocate(gross) or allocate(running, places=4) != allocate(value, places=4)):
        raise InconsistentFill(error)
    return result


def corrected_chunks(rows, price, gross, fee, *, fee_only, order=None, cumulative=None, prefix=None,
                     prefix_value=None, confirmed=None):
    """Keep confirmed executions intact and allocate cumulative rounding to the unconfirmed suffix."""
    qty = sum(r["delta_qty"] for r in rows)
    locked = 0
    locked_fee = locked_gross = Decimal(0)
    if not fee_only and prefix is not None:
        locked, confirmed_value, locked_gross, locked_fee = _confirmed_totals(rows, prefix, prefix_value)
        value = decimal_amount(cumulative) - confirmed_value
        if qty > locked:
            price = allocate(value, 1, qty - locked, 4)
            if not within_limit(order, price, qty - locked, value):
                raise InconsistentFill("尚未確認的成交價格與原限價不符，請核對成交明細。")
        elif locked_gross != allocate(gross):
            raise InconsistentFill("已確認成交金額與明細不符，請核對成交明細。")

    keep_fees = fee_only and allocate(fee) == sum(allocate(r["fee_usd"]) for r in rows)
    fee_start = locked if allocate(fee) >= locked_fee and (qty > locked or allocate(fee) == locked_fee) else 0
    suffix_gross = allocate(gross) - locked_gross
    suffix_fee = allocate(fee) - (locked_fee if fee_start else 0)
    previous_gross = previous_fee = Decimal(0)
    for row in rows:
        end = row["cum_filled_qty"]
        part_price, part_gross, part_fee = row["fill_price"], row["notional_usd"], row["fee_usd"]
        if confirmed is not None:
            match = confirmed[row["id"]]
            part_price, part_gross = match["fill_price"], match["notional_usd"]
        elif not fee_only and end > locked:
            target = allocate(suffix_gross, end - locked, qty - locked)
            part_price, part_gross = float(price), cents(target, -previous_gross)
            previous_gross = target
            if part_gross <= 0:
                raise InconsistentFill("成交明細金額異常，未更動帳款。")
        if not keep_fees and end > fee_start:
            target = allocate(suffix_fee, end - fee_start, qty - fee_start)
            part_fee = cents(target, -previous_fee)
            previous_fee = target
        yield row, part_price, part_gross, part_fee


def excess_amounts(gross, fee, excess: int, qty: int) -> tuple[Decimal, Decimal]:
    """Round excess principal and fees separately. The owned portion gets the residual cents."""
    if not 0 <= excess <= qty or qty <= 0:
        raise InconsistentFill("成交股數分攤異常，請核對帳款。")
    return allocate(gross, excess, qty), allocate(fee, excess, qty)


def valid_attribution(row) -> bool:
    fee = decimal_amount(row["fee_usd"])
    if not fee.is_finite() or fee < 0:
        return False
    owned, excess, qty = row["owned_qty"], row["excess_qty"], row["delta_qty"]
    if owned is None:
        return excess == row["excess_cash_delta"] == 0
    if owned < 0 or excess < 0 or owned + excess != qty or qty <= 0:
        return False
    gross, fee = excess_amounts(row["notional_usd"], row["fee_usd"], excess, qty)
    return row["excess_cash_delta"] == ledger_raw(gross - fee)


@dataclass
class OwnerReplay:
    gross_delta: Decimal = Decimal(0)
    basis_delta: Decimal = Decimal(0)
    fee_delta: Decimal = Decimal(0)
    exact_gross: Decimal | None = None
    sales: dict[str, Decimal] = field(default_factory=dict)
    sale_basis: Decimal | None = None
    sale_average: float | None = None
    remaining_basis: Decimal | None = None
    remaining_average: float = 0
    next_cycle_orders: tuple[str, ...] = ()

    @property
    def realized(self) -> float:
        return cents(*self.sales.values())

    def apply_remaining(self, owner):
        owner.pure_cost = cents(self.exact_gross)
        owner.total_cost_basis = cents(self.remaining_basis)
        owner.avg_cost = self.remaining_average


@dataclass
class _Inventory:
    gross: Decimal = Decimal(0)
    basis: Decimal = Decimal(0)
    fees: Decimal = Decimal(0)

    def buy(self, row):
        self.gross += allocate(row["notional_usd"])
        self.fees += allocate(row["fee_usd"])
        self.basis += allocate(row["notional_usd"]) + allocate(row["fee_usd"])

    def sell(self, sold: int, held: int) -> Decimal:
        cost = allocate(self.basis, sold, held)
        self.basis -= cost
        self.gross -= allocate(self.gross, sold, held)
        self.fees -= allocate(self.fees, sold, held)
        return cost


def _opening_checkpoint(raw: str) -> tuple[int, int, Decimal, Decimal]:
    try:
        data = json.loads(raw)
        values = [data[k] for k in ("after_rowid", "shares", "basis_raw", "gross_raw", "fee_raw")]
        if any(type(v) is not int or v < 0 for v in values):
            raise ValueError
        start, shares, basis, gross, fee = values
        if (gross + fee != basis or basis % 100 or gross % 100
                or bool(shares) != bool(gross) or (not shares and basis)):
            raise ValueError
        return start, shares, Decimal(gross) / 10000, Decimal(basis) / 10000
    except (KeyError, ValueError, TypeError) as exc:
        raise InconsistentFill("持倉轉移紀錄不完整，請核對帳款。") from exc


def verify_basket_cycle(rows, holdings, *, closing_fill=None):
    """Prove opening inventory from the ending positions, then replay every constituent."""
    remaining = dict(holdings)
    error = "整籃歷史成交與持股不符，請核對輪次與持倉。"
    boundary = None
    if any(q < 0 for q in remaining.values()):
        raise InconsistentFill(error)
    for i in reversed(range(len(rows))):
        row = rows[i]
        symbol, qty = row["symbol"], row["qty"]
        if (not valid_attribution(row) or row["action"] not in ("BUY", "SELL")
                or qty <= 0 or row["excess_qty"] or symbol not in remaining):
            raise InconsistentFill(error)
        if row["action"] == "SELL" and i + 1 < len(rows) and not any(remaining.values()):
            # Only an inserted, dated liquidation of the entire basket can start a new round.
            if (row["id"] != closing_fill or len(holdings) < 2 or boundary is not None
                    or any(r["action"] != "BUY" for r in rows[i + 1:])):
                raise InconsistentFill("歷史賣出將跨越整籃清倉換輪，請核對輪次與持倉。")
            boundary = i + 1
        remaining[symbol] += qty if row["action"] == "SELL" else -qty
        if remaining[symbol] < 0:
            raise InconsistentFill(error)
    if boundary is None:
        return ()
    prior, later = rows[:boundary], rows[boundary:]
    ids = tuple(dict.fromkeys(r["order_id"] for r in later))
    try:
        exit_time = datetime.fromisoformat(prior[-1]["created_at"])
        if (exit_time.tzinfo is None or any(r["order_id"] in ids for r in prior)
                or any(datetime.fromisoformat(r["created_at"]) <= exit_time for r in later)):
            raise InconsistentFill(error)
    except (ValueError, TypeError) as exc:
        raise InconsistentFill("無法證明整籃清倉早於下一輪買進，保留待核對。") from exc
    for i, row in enumerate(rows):
        remaining[row["symbol"]] += row["qty"] if row["action"] == "BUY" else -row["qty"]
        if remaining[row["symbol"]] < 0 or (i + 1 == boundary and any(remaining.values())):
            raise InconsistentFill(error)
    if remaining != holdings:
        raise InconsistentFill(error)
    return ids


def replay_owner(order: OrderRecord, shares: int, rows: list[dict], original: list[dict],
                 checkpoint: str | None, *, appended_id=None, expected_position=None,
                 reset_on_flat=False, average_places=2) -> OwnerReplay:
    """Replay both bases, rounding each sale independently before taking the difference."""
    prior = {r["id"]: r for r in original}
    error = "無法依成交明細還原持倉成本，請核對成交與轉移紀錄。"
    if checkpoint:
        start, held, gross, basis = _opening_checkpoint(checkpoint)
        rows = [f for f in rows if f["rowid"] > start]
    else:
        net = sum(r["qty"] if r["action"] == "BUY" else -r["qty"] for r in rows)
        held = max(0, shares - net)
        gross = basis = Decimal(0)
    if not prior or {r["id"] for r in rows if r["order_id"] == order.id} != prior.keys():
        raise InconsistentFill(error)

    # Without an opening basis only a correction with no intervening sale is provable.
    unknown_opening = held > 0 and not checkpoint
    inserted_sale = appended_id if order.action == "SELL" else None
    if (expected_position is not None and unknown_opening) or (inserted_sale and inserted_sale not in prior):
        raise InconsistentFill(error)
    split = OwnerReplay()

    def run(stream, expected):
        inventory = _Inventory(gross, basis, basis - gross)
        quantity = held
        average = ledger_number(gross, 1, held, average_places) if held else 0
        costs = {}
        seen = False
        for i, row in enumerate(stream):
            qty = row["qty"]
            if not valid_attribution(row) or qty < 0 or row["delta_qty"] <= 0:
                raise InconsistentFill(error)
            if row["action"] == "BUY":
                seen |= row["id"] in prior
                inventory.buy(row)
                quantity += qty
                average = ledger_number(inventory.gross, 1, quantity, average_places)
            elif qty:
                if (seen and unknown_opening) or qty > quantity or row["action"] != "SELL":
                    raise InconsistentFill(error)
                oid = row["order_id"]
                paid = inventory.sell(qty, quantity)
                if row["id"] == inserted_sale:
                    # The caller settles this sale once, using its historical basis.
                    split.sale_basis, split.sale_average = paid, average
                else:
                    costs[oid] = costs.get(oid, Decimal(0)) + paid
                quantity -= qty
                if reset_on_flat and not quantity and i < len(stream) - 1:
                    raise InconsistentFill("歷史賣出將跨越清倉換輪，請核對輪次與持倉。")
        if quantity != expected:
            raise InconsistentFill(error)
        return inventory, costs, average if quantity else 0

    # A late BUY is already settled at the end of the old stream. A late SELL
    # must be proven before settlement, including sales it would displace.
    previous = [{**row, **prior.get(row["id"], {})} for row in rows if row["id"] != inserted_sale]
    previous.sort(key=lambda r: (r["id"] == appended_id, fill_sort_key(r, r["rowid"])))
    before, old_costs, _ = run(previous, shares + (prior[inserted_sale]["delta_qty"] if inserted_sale else 0))
    if expected_position is not None and (before.gross, before.basis) != expected_position:
        raise InconsistentFill(error)
    after, new_costs, average = run(rows, shares)
    if inserted_sale:
        if split.sale_basis is None:
            raise InconsistentFill(error)
    if expected_position is not None:
        split.remaining_basis, split.remaining_average = after.basis, average
    split.sales = {oid: paid - new_costs[oid] for oid, paid in old_costs.items() if paid != new_costs[oid]}
    split.gross_delta = after.gross - before.gross
    split.basis_delta = after.basis - before.basis
    split.fee_delta = after.fees - before.fees
    if expected_position is not None or (held and not unknown_opening):
        split.exact_gross = after.gross
    return split
