"""Moving-average spot inventory rebuilt from the same execution order as US fees."""
from __future__ import annotations

import json

from . import order_review as review
from .calculator import allocate, cents, execution_key, fill_sort_key, gross_after_sale, held_gross
from .fill_accounting import InconsistentFill, excess_amounts, valid_attribution
from ..models import ManualPosition, ManualRealizedPnLEntry


def empty_position(symbol):
    return ManualPosition(symbol=symbol, shares=0, avg_cost=0, pure_cost=0, total_cost_basis=0)


def checkpoint(db, symbol):
    pos = db.get_manual_position(symbol)
    opening = pos.model_dump_json(context={"ledger": True}) if pos and pos.shares else "null"
    db.set_kv("spot_seed:" + symbol, opening)


def owner_checkpoint(order, bot=None):
    if order.leg_type == "custom_etf":
        return f"etf_opening:{order.bot_id}:{order.symbol}"
    cycle = order.cycle_count or bot.cycle_count
    if bot.custom_etf_id:
        return f"basket_opening:{bot.id}:{cycle}:{order.symbol}"
    return f"bot_transfer_ckpt:{bot.id}:{cycle}"


def _before_owner_fill(db, order, created_at, seq):
    bot = None
    if order.leg_type == "custom_etf":
        etf = db.get_custom_etf_checked(order.bot_id)
        if not etf:
            return False
        owner = next((c for c in etf.constituents if c.symbol == order.symbol), None)
    else:
        bot = db.get_bot_checked(order.bot_id)
        if not bot:
            return False
        if order.cycle_count != bot.cycle_count and (order.cycle_count is not None or bot.cycle_count > 1):
            raise InconsistentFill("歷史成交所屬輪次已結束，請核對原輪次、提利與持倉後再入帳。")
        order.cycle_count = bot.cycle_count
        owner = next((c for c in bot.etf_constituents if c.symbol == order.symbol), None) if bot.custom_etf_id else bot
    rows = db.owner_fills_chronological(order)
    if not rows and owner:
        shares = bot.total_shares if owner is bot else owner.shares
        key = owner_checkpoint(order, bot)
        if shares and not db.get_kv(key):
            db.record_transfer_checkpoint(key, shares, owner.total_cost_basis, held_gross(owner, shares))
    # A later buy in a different constituent can hide an earlier basket-wide exit.
    if (bot and bot.custom_etf_id and bot.auto_reset_cycle and bot.strategy_type == "wide_grid"
            and order.action == "SELL"):
        rows = db.owner_fills_chronological(order, basket=True)
    if not rows:
        return False
    pending = execution_key(created_at, seq, order.id, max(r["rowid"] for r in rows) + 1)
    return any((order.action == "SELL" or r["action"] == "SELL")
               and fill_sort_key(r, r["rowid"]) > pending for r in rows)


def before_fill(db, order, created_at, seq):
    """Freeze unbacked inventory before the first fill. Equal keys append by rowid."""
    if order.bot_id and order.leg_type != "spot":
        return _before_owner_fill(db, order, created_at, seq)
    symbol = order.symbol
    with db.atomic() as conn:
        last = conn.execute("""
            SELECT f.created_at, f.order_id, f.deal_seq
            FROM order_fills f JOIN orders o ON o.id=f.order_id
            WHERE f.symbol=? AND (COALESCE(o.bot_id,'')='' OR json_extract(o.data,'$.leg_type')='spot')
            ORDER BY f.created_at DESC LIMIT 1
        """, (symbol,)).fetchone()
    if last is None:
        checkpoint(db, symbol)
        return False
    if db.get_kv("spot_seed:" + symbol) is None:
        # An upgraded ledger with existing fills must not seed today's shares again.
        db.set_kv("spot_seed:" + symbol, "null")
    if last["created_at"] != created_at:
        return last["created_at"] > created_at
    rows = db.owner_fills_chronological(order)
    return fill_sort_key(rows[-1]) > execution_key(created_at, seq, order.id, 0)


def buy(pos, qty, gross, fee):
    pos.pure_cost = cents(held_gross(pos, pos.shares), gross)
    pos.shares += qty
    pos.avg_cost = cents(allocate(pos.pure_cost, 1, pos.shares))
    pos.total_cost_basis = cents(pos.total_cost_basis, gross, fee)


def sell(pos, qty, gross, fee):
    cost = (allocate(pos.total_cost_basis, qty, pos.shares) if pos.total_cost_basis > 0
            else allocate(pos.avg_cost, qty))
    realized = cents(gross, -fee, -cost)
    pos.pure_cost = gross_after_sale(pos, pos.shares, qty)
    pos.shares -= qty
    pos.total_cost_basis = max(0, cents(pos.total_cost_basis, -cost))
    pos.realized_pnl_usd = cents(pos.realized_pnl_usd, realized)
    return realized


def _sale_receipts(conn, order_id):
    # Older ledgers used random receipt IDs. Pair still-active sales in insertion order.
    entries = {}
    for row in conn.execute("SELECT data FROM manual_realized_pnl WHERE order_id=? ORDER BY rowid", (order_id,)):
        entry = ManualRealizedPnLEntry.model_validate_json(row["data"])
        if entry.shares_sold > 0:
            entries[entry.id] = entry
        elif entry.shares_sold < 0 and entries:
            entries.popitem()
    return entries


def _save_sale(db, conn, receipts, entry, capture):
    """Update the original realized entry in place so duplicate polls cannot add profit."""
    if entry.order_id not in receipts:
        receipts[entry.order_id] = _sale_receipts(conn, entry.order_id)
    group = receipts[entry.order_id]
    prior = group.pop(entry.id, None)
    if prior is None:
        # A newly split slice can precede the original cumulative fill. Never
        # consume a receipt keyed to that later fill as a legacy random ID.
        legacy = next((key for key in group if not key.startswith("mpnl-fill-")), None)
        if legacy is not None:
            prior = group.pop(legacy)
    if prior is None:
        if capture is not None:
            capture.setdefault("pre_sales", {})[entry.id] = None
            capture.setdefault("post_sales", {})[entry.id] = entry.model_dump()
        db.save_manual_realized_pnl(entry)
        return
    entry.id, entry.created_at = prior.id, prior.created_at
    if prior == entry:
        return
    if prior.order_id != entry.order_id or prior.symbol != entry.symbol:
        raise InconsistentFill("成交與已實現損益紀錄不符，請核對帳務。")
    if capture is not None:
        capture.setdefault("pre_sales", {}).setdefault(entry.id, prior.model_dump())
        capture.setdefault("post_sales", {})[entry.id] = entry.model_dump()
    conn.execute("UPDATE manual_realized_pnl SET realized_pnl_usd=?, data=? WHERE id=?",
                 (entry.realized_pnl_usd, entry.model_dump_json(), entry.id))


def replay(db, order, *, capture=None):
    """Reprice ownership only. Cash was already settled once by the caller in this transaction."""
    symbol = order.symbol
    seed = db.get_kv("spot_seed:" + symbol)
    transfer = db.get_kv("manual_transfer_ckpt:" + symbol)
    start = json.loads(transfer)["after_rowid"] if transfer else 0
    rows = [r for r in db.owner_fills_chronological(order) if r["rowid"] > start]
    if not any(r["order_id"] == order.id for r in rows):
        raise InconsistentFill("成交早於持倉轉移紀錄，無法自動重算成本。")
    pos = ManualPosition.model_validate_json(seed) if seed and seed != "null" else empty_position(symbol)
    if pos.symbol != symbol or pos.shares < 0:
        raise InconsistentFill("現股期初持倉紀錄不符，請核對帳務。")
    current = db.get_manual_position(symbol)
    totals, receipts = {}, {}
    with db.atomic() as conn:
        for row in rows:
            qty, gross, fee = row["delta_qty"], row["notional_usd"], row["fee_usd"]
            if qty <= 0 or not valid_attribution(row):
                raise InconsistentFill("現股成交明細不符，請核對帳務。")
            if row["action"] == "BUY":
                buy(pos, qty, gross, fee)
                continue
            # The reported excess is a separate cashflow, never a second sale of owned inventory.
            sold = row["qty"]
            if not sold:
                continue
            if row["action"] != "SELL" or sold > pos.shares:
                raise InconsistentFill("現股成交時序與庫存不符，請核對帳務。")
            oid = row["order_id"]
            totals.setdefault(oid, 0)
            extra_gross, extra_fee = excess_amounts(gross, fee, qty - sold, qty)
            avg = pos.avg_cost
            proceeds, paid = cents(gross, -extra_gross), cents(fee, -extra_fee)
            profit = sell(pos, sold, proceeds, paid)
            totals[oid] = cents(totals[oid], profit)
            entry = ManualRealizedPnLEntry(
                id="mpnl-" + row["id"], order_id=oid, symbol=symbol, shares_sold=sold, avg_cost=avg,
                sell_price=row["fill_price"], gross_proceeds_usd=proceeds, fee_usd=paid,
                realized_pnl_usd=profit, created_at=row["created_at"],
            )
            _save_sale(db, conn, receipts, entry, capture)
            if not pos.shares:
                pos = empty_position(symbol)
        if pos.shares != (current.shares if current else 0):
            raise InconsistentFill("無法依成交與期初持倉還原現股股數，請核對帳務。")
        for oid, total in totals.items():
            sale = order if oid == order.id else db.get_order_by_id(oid)
            if not sale or sale.action != "SELL" or sale.symbol != symbol:
                raise InconsistentFill("無法核對現股歷史賣單。")
            if sale.booked_realized_profit_usd == total:
                continue
            prior = sale.booked_realized_profit_usd
            sale.booked_realized_profit_usd = total
            if sale is not order:
                review.capture_sale(db, capture, sale, prior, sale.booked_skimmed_profit_usd)
            db.save_order(sale)
        if pos.shares:
            db.save_manual_position(pos)
        else:
            db.delete_manual_position(symbol)
