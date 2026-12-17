"""Stable review request identity and the reversible fields of an order."""
from __future__ import annotations

import hashlib
import json
import uuid
from types import SimpleNamespace

from ..models import (
    AppSettings, US_FEE_FIELDS, CashflowEntry, ManualRealizedPnLEntry, OrderRecord,
    QueuedCompensationOrder, ledger_raw,
)
from .calculator import allocate, cents, held_gross, us_fee_timeline
from .fill_accounting import InconsistentFill, excess_amounts, valid_attribution


class ReviewConflict(ValueError):
    """A stale form, duplicate key or reversed request must return HTTP 409."""


REVERSED = "此筆本機人工補登已沖銷，未重複入帳。請重新整理，核對帳務後使用新的操作識別碼。"
STALE = "本機帳務核對內容或委託狀態已變更，本次未更動帳款。請重新整理並核對成交後再操作。"
INCOMPLETE = "補登快照的本金、費用、持倉成本或損益與帳本不符，未沖銷。請核對成交明細與帳本。"


def request_digest(action, target, price, quantity, fee, broker_id, fee_only, note):
    # Keep the field order and raw units of review_request_digest in review_verification.cpp.
    payload = {
        "action": 1 if action == "mark_filled" else 0, "target": target,
        "fill_price": ledger_raw(price) if price is not None else None, "filled_quantity": quantity,
        "fee": ledger_raw(fee) if fee is not None else None, "broker_order_id": (broker_id or "").strip(),
        "fee_only": fee_only, "note": note,
    }
    data = json.dumps(payload, ensure_ascii=False, separators=(",", ":"))
    return hashlib.sha256(data.encode()).hexdigest()


def replay_review(db, key, order, digest):
    cached = db.get_idempotency_result(key)
    if cached is None:
        return None
    if cached.get("status") == "reversed":
        raise ReviewConflict(REVERSED)
    result = cached.get("result")
    if (cached.get("kind") != "resolve_review" or not isinstance(result, dict)
            or result.get("order", {}).get("id") != order.id):
        raise ReviewConflict("此操作識別碼已用於其他委託，未變更本機帳務。請重新整理後再核對。")
    if (cached.get("request_sha256") != digest or not cached.get("target_revision")
            or cached.get("result_revision") != order.review_revision()):
        raise ReviewConflict(STALE)
    return {**result, "idempotent_replay": True}


def remember_review(db, key, order, digest, target, result):
    if key:
        db.save_idempotency_result(key, {
            "kind": "resolve_review", "order_id": order.id, "request_sha256": digest,
            "target_revision": target, "result_revision": order.review_revision(), "result": result,
        })
        db.set_kv("review_idem_key:" + order.id, key)


def tombstone_review(db, order_id, revision, now):
    link = "review_idem_key:" + order_id
    key = db.get_kv(link)
    if not key:
        return
    cached = db.get_idempotency_result(key)
    if cached and (cached.get("kind") != "resolve_review" or cached.get("order_id") != order_id):
        raise ReviewConflict(STALE)
    tombstone = {"status": "reversed", "reversed_at": now, "order_id": order_id, "prior_revision": revision}
    db.save_idempotency_result(key, tombstone)
    db.save_idempotency_result("#http#" + key, tombstone)
    db.delete_kv(link)


def order_snapshot(order: OrderRecord) -> dict:
    snapshot = order.model_dump(context={"ledger": True}, include={
        "filled_quantity", "cum_filled_value_usd", "booked_fee_usd", "booked_realized_profit_usd",
        "booked_skimmed_profit_usd", "fill_price", "notional_usd", "fee_usd", "status",
        "last_fractional_qty", "acknowledged_fractional_qty", "tentative_fill_price", "pricing_requires_deals", "review_kind",
    })
    snapshot["fee_manually_verified"] = order.fee_manually_verified
    snapshot["booked_notional_usd"] = cents(order.notional_usd) if order.filled_quantity else 0
    return snapshot


def execution_snapshot(db, order_id):
    rows = db.list_order_fills(order_id)
    for row in rows:
        row["excess_cash_delta"] /= 10000
    return rows


def owner_snapshot(db, order):
    etf = bot = pos = None
    if order.leg_type == "custom_etf" and order.bot_id:
        etf = db.get_custom_etf_checked(order.bot_id)
    elif order.bot_id and order.leg_type != "spot":
        bot = db.get_bot_checked(order.bot_id)
    else:
        pos = db.get_manual_position(order.symbol)
    if order.bot_id and order.leg_type != "spot" and not (bot or etf):
        raise InconsistentFill("找不到原始持倉，未執行補登。請核對委託與帳本。")
    return {k: obj.model_dump(context={"ledger": True}) if obj else None for k, obj in (
        ("bot_json", bot), ("etf_json", etf), ("manual_pos_json", pos),
    )}


def owner_amounts(order, snapshot, prefix):
    row = snapshot.get(prefix + "_bot_json") or snapshot.get(prefix + "_etf_json")
    if row:
        if row["id"] != order.bot_id:
            raise InconsistentFill(INCOMPLETE)
        components = row.get("constituents") if order.leg_type == "custom_etf" else (
            row["etf_constituents"] if row.get("custom_etf_id") else None
        )
        if components is not None:
            row = next((c for c in components if c["symbol"] == order.symbol), None)
    else:
        row = snapshot.get(prefix + "_manual_pos_json")
    if not row:
        return 0, 0, 0, False
    if row["symbol"] != order.symbol:
        raise InconsistentFill(INCOMPLETE)
    shares = row["total_shares"] if "total_shares" in row else row["shares"]
    owner = SimpleNamespace(**{"pure_cost": None, **row})
    return shares, row["total_cost_basis"], cents(held_gross(owner, shares)), owner.pure_cost is not None


def capture_principal(order, snap):
    _, _, opening, pre_explicit = owner_amounts(order, snap, "pre")
    _, _, closing, post_explicit = owner_amounts(order, snap, "post")
    snap.update(
        revision_id="rev-" + uuid.uuid4().hex[:24], opening_principal=opening, closing_principal=closing,
        opening_principal_explicit=pre_explicit, closing_principal_explicit=post_explicit,
        correction_held_gross_delta=(cents(closing, -opening, -snap.get("execution_gross", 0))
                                     if order.action == "BUY" else 0),
    )
    if snap["delta_qty"]:
        execution = snap["post_order_fills"][-1]
        snap.update(
            execution_symbol=order.symbol, owned_qty=snap["delta_qty"] - execution["excess_qty"],
            excess_qty=execution["excess_qty"], excess_cash_delta=execution["excess_cash_delta"],
        )


def validate_reversal(order, snap):
    """Validate the signed cash movement and principal independently of the form's revision."""
    pre, post = snap["pre_order"], snap["post_order"]
    if snap["version"] not in (1, 2, 3) or not post:
        raise InconsistentFill(INCOMPLETE)
    current = order_snapshot(order)
    if any(current[k] != v for k, v in post.items() if k in current):
        raise InconsistentFill("此委託在人工補登後已有券商後續成交或均價校正，禁止自動沖銷，請核對券商明細與庫存")
    qty = snap["delta_qty"]
    if (qty < 0 or (qty == 0) != bool(snap.get("price_only_manual"))
            or qty != order.filled_quantity - pre["filled_quantity"]):
        raise InconsistentFill(INCOMPLETE)
    gross = cents(order.notional_usd, -pre["notional_usd"] if pre["filled_quantity"] else 0)
    fee = cents(order.booked_fee_usd, -pre["booked_fee_usd"])
    buy = order.action == "BUY"
    cash = cents(snap["delta_broker_cash_usd"], snap["delta_skimmed_pool_usd"])
    if (gross != snap["delta_gross_usd"] or fee != snap["delta_fee_usd"]
            or cash != cents(-gross if buy else gross, -fee)
            or cents(order.booked_realized_profit_usd, -pre["booked_realized_profit_usd"]) != snap["delta_realized_profit_usd"]
            or cents(order.booked_skimmed_profit_usd, -pre["booked_skimmed_profit_usd"]) != snap["delta_skimmed_profit_usd"]):
        raise InconsistentFill(INCOMPLETE)
    held, basis, opening, explicit = owner_amounts(order, snap, "pre")
    remaining, end_basis, closing, end_explicit = owner_amounts(order, snap, "post")
    owned = qty if buy else min(qty, held)
    if remaining != held + (owned if buy else -owned):
        raise InconsistentFill(INCOMPLETE)
    if "revision_id" not in snap:
        if owned != qty and "recorded_cashflows" not in snap:
            raise InconsistentFill(INCOMPLETE)
        return
    if buy:
        expected = cents(opening, snap.get("execution_gross", 0), snap["correction_held_gross_delta"])
    else:
        expected = cents(opening, -allocate(opening, owned, held)) if held else 0
    if (opening != snap["opening_principal"] or closing != snap["closing_principal"] or expected != closing
            or explicit != snap["opening_principal_explicit"] or end_explicit != snap["closing_principal_explicit"]
            or (explicit and opening > basis) or (end_explicit and closing > end_basis)
            or (qty and (snap["owned_qty"] != owned or snap["excess_qty"] != qty - owned
                         or snap["execution_symbol"] != order.symbol))):
        raise InconsistentFill(INCOMPLETE)


def capture_sale(db, capture, sale, pre_realized, pre_skimmed):
    """A change in cost basis can also reprice a sale outside the fee schedule."""
    if capture is None:
        return
    changes = capture.setdefault("affected_sell_orders", [])
    change = next((item for item in changes if item["id"] == sale.id), None)
    if change is None:
        change = dict(id=sale.id, pre_realized=pre_realized, pre_skimmed=pre_skimmed,
                      order_fills=execution_snapshot(db, sale.id))
        changes.append(change)
    change.update(post_realized=sale.booked_realized_profit_usd, post_skimmed=sale.booked_skimmed_profit_usd,
                  post_order=sale.model_dump(mode="json", context={"ledger": True}))


def reverse_related_sales(db, order, snap):
    seen = set()
    for change in snap.get("affected_sell_orders", []):
        sale = db.get_order_by_id(change["id"])
        if "post_order" in change and (
                not sale or sale.model_dump(mode="json", context={"ledger": True}) != change["post_order"]
                or execution_snapshot(db, sale.id) != change["order_fills"]):
            raise ReviewConflict(STALE)
        if (not sale or sale.id in seen or order.action != "BUY" or sale.action != "SELL"
                or sale.bot_id != order.bot_id or sale.symbol != order.symbol
                or sale.booked_realized_profit_usd != change["post_realized"]
                or sale.booked_skimmed_profit_usd != change["post_skimmed"]):
            raise InconsistentFill("關聯賣出委託在人工補登後已有後續變動，禁止自動沖銷，請人工核對帳本")
        seen.add(sale.id)
        sale.booked_realized_profit_usd = change["pre_realized"]
        sale.booked_skimmed_profit_usd = change["pre_skimmed"]
        db.save_order(sale)


def restore_manual_sales(db, conn, snap, now):
    """Undo in-place changes to sale receipts. Return the PnL delta already undone."""
    before, after = snap.get("pre_sales", {}), snap.get("post_sales", {})
    if before.keys() != after.keys():
        raise InconsistentFill(INCOMPLETE)
    delta = 0
    for key, original in before.items():
        post = ManualRealizedPnLEntry.model_validate(after[key])
        row = conn.execute("SELECT data,realized_pnl_usd FROM manual_realized_pnl WHERE id=?", (key,)).fetchone()
        if (not row or post.id != key or row["realized_pnl_usd"] != post.realized_pnl_usd
                or ManualRealizedPnLEntry.model_validate_json(row["data"]) != post):
            raise ReviewConflict(STALE)
        if original is None:
            undo = post.model_copy(update={
                "id": f"mpnl-{uuid.uuid4().hex[:8]}", "created_at": now,
                "shares_sold": -post.shares_sold, "gross_proceeds_usd": -post.gross_proceeds_usd,
                "fee_usd": -post.fee_usd, "realized_pnl_usd": -post.realized_pnl_usd,
            })
            db.save_manual_realized_pnl(undo)
            delta = cents(delta, post.realized_pnl_usd)
            continue
        prior = ManualRealizedPnLEntry.model_validate(original)
        if prior.id != key or prior.order_id != post.order_id or prior.symbol != post.symbol:
            raise InconsistentFill(INCOMPLETE)
        conn.execute("UPDATE manual_realized_pnl SET data=?, realized_pnl_usd=? WHERE id=?",
                     (prior.model_dump_json(), prior.realized_pnl_usd, key))
        delta = cents(delta, post.realized_pnl_usd, -prior.realized_pnl_usd)
    return delta


def fee_state(db, order):
    pools = db.get_pools()
    return {
        "order": order.model_dump(mode="json", context={"ledger": True}),
        "order_fills": execution_snapshot(db, order.id),
        "owner": owner_snapshot(db, order),
        "broker_cash_usd": pools.broker_cash_usd,
        "skimmed_cash_pool_usd": pools.skimmed_cash_pool_usd,
    }


def record_downstream(db, conn, snap, prior, other, changes, ledger_start):
    post = fee_state(db, other)
    prior["sales"] = changes.get("pre_sales", {})
    post["sales"] = changes.get("post_sales", {})
    post["affected_sell_orders"] = changes.get("affected_sell_orders", [])
    post["recorded_cashflows"] = [json.loads(r[0]) for r in conn.execute(
        "SELECT data FROM cashflow_ledger WHERE rowid>? ORDER BY rowid", (ledger_start,))]
    snap["pre_downstream"][other.id] = prior
    snap["post_downstream"][other.id] = post


def _restore_fee_owner(conn, before, after):
    # A fee correction only updates existing owners. Preserve their timestamp too:
    # adjacent corrections in one cascade may share the very same owner.
    for field, table, key in (("bot_json", "bots", "id"), ("etf_json", "custom_etfs", "id"),
                              ("manual_pos_json", "manual_positions", "symbol")):
        old, new = before[field], after[field]
        if old == new:
            continue
        if not old or not new or old[key] != new[key]:
            raise InconsistentFill(INCOMPLETE)
        if conn.execute(f"UPDATE {table} SET data=?, updated_at=? WHERE {key}=?",
                        (json.dumps(old, ensure_ascii=False), old["updated_at"], old[key])).rowcount != 1:
            raise ReviewConflict(STALE)


def undo_pool_delta(pools, cash, skim):
    # If skim was withdrawn subsequently, its shortfall comes from broker cash.
    taken = min(pools.skimmed_cash_pool_usd, skim) if skim > 0 else skim
    pools.skimmed_cash_pool_usd = cents(pools.skimmed_cash_pool_usd, -taken)
    pools.broker_cash_usd = cents(pools.broker_cash_usd, -cash, -skim, taken)


def _triggered_protections(conn, symbol):
    """Read the shared per-symbol rule set and older one-rule records."""
    for row in conn.execute("""
            SELECT key,value FROM kv_store WHERE key=? OR key GLOB 'spot_protection:*'
    """, ("pos_prot:" + symbol,)):
        try:
            data = json.loads(row["value"])
            shared = row["key"].startswith("pos_prot:")
            if not isinstance(data, dict):
                raise ValueError
            keyed_by_symbol = shared or row["key"] == "spot_protection:" + symbol
            if not keyed_by_symbol and data.get("symbol") != symbol:
                continue
            if data.get("symbol", symbol) != symbol:
                raise ValueError
            rules = data["rules"] if shared else [data]
            if not isinstance(rules, list):
                raise ValueError
            for guard in rules:
                if not isinstance(guard, dict) or not isinstance(guard.get("status"), str) or not guard["status"].strip():
                    raise ValueError
                if guard["status"].strip().lower() != "triggered":
                    continue
                target = (guard["target_shares"] if shared else
                          guard.get("target_shares", guard.get("quantity", guard.get("shares"))))
                filled = guard["filled_shares"] if shared else guard.get("filled_shares", 0)
                if type(target) is not int or target <= 0 or type(filled) is not int or filled < 0:
                    raise ValueError
                linked = guard.get("linked_order_ids", [])
                if (not isinstance(linked, list) or any(not isinstance(i, str) for i in linked)
                        or any(guard.get(k) is not None and not isinstance(guard[k], str)
                               for k in ("order_id", "comp_id", "linked_comp_id"))):
                    raise ValueError
                yield guard, max(target - filled, 0)
        except (KeyError, TypeError, ValueError) as exc:
            raise ReviewConflict("無法核對賣出保護規則或股數，未沖銷。") from exc


def check_spot_reservations(db, conn, order, snap):
    """Count live commitments inside BEGIN IMMEDIATE, including unsent protection triggers."""
    if (order.bot_id and order.leg_type != "spot") or order.action != "BUY" or not snap["delta_qty"]:
        return
    shares = (snap.get("pre_manual_pos_json") or {}).get("shares", 0)
    active = [o for o in db.list_reserved_orders() if o.symbol == order.symbol and o.action == "SELL"
              and (not o.bot_id or o.leg_type == "spot")]
    committed = 0
    by_order, by_comp = {}, {}
    for child in active:
        outstanding = max(0, child.quantity - child.filled_quantity)
        committed += outstanding
        by_order[child.id] = (child.id, outstanding)
        if child.broker_order_id:
            by_order[child.broker_order_id] = (child.id, outstanding)
        if child.comp_id:
            by_comp[child.comp_id] = by_comp.get(child.comp_id, 0) + outstanding
    for row in conn.execute("""
            SELECT data FROM compensation_queue WHERE status IN ('queued','processing','resting_limit')
    """):
        try:
            comp = QueuedCompensationOrder.model_validate_json(row["data"])
        except ValueError as exc:
            raise ReviewConflict("無法核對賣出預約，未沖銷。") from exc
        if comp.symbol != order.symbol or comp.source != "spot" or comp.action != "SELL":
            continue
        # Existing children are already reserved above. A processing split
        # can still have an unsent remainder that recovery will enqueue.
        sent = sum(o.quantity for o in db.find_orders_by_comp_id(comp.id) if o.status != "rejected")
        unsent = max(0, (comp.planned_exec_qty or comp.quantity) - sent)
        committed += unsent
        by_comp[comp.id] = by_comp.get(comp.id, 0) + unsent
    # A child can cover only part of a trigger. Its order and queue references may overlap.
    for guard, quantity in _triggered_protections(conn, order.symbol):
        refs = [*guard.get("linked_order_ids", []), guard.get("order_id")]
        linked = dict(by_order[i] for i in refs if i in by_order)
        covered = max(sum(linked.values()), by_comp.get(guard.get("comp_id"), 0),
                      by_comp.get(guard.get("linked_comp_id"), 0))
        committed += max(0, quantity - covered)
    if shares < committed:
        raise ReviewConflict(f"沖銷後僅剩 {shares} 股，低於已圈存或已觸發保護的賣出股數 {committed} 股，未沖銷。")


def fee_versions(rows, *, required=None):
    """Validate only the rate fields, once per version. Legacy rows have no contract."""
    cache, versions = {}, {}
    for row in rows:
        if not row["id"] or (required is not None and row["order_id"] not in required):
            continue
        raw = row["fee_version"]
        if raw is None and required is None:
            continue
        if raw not in cache:
            try:
                values = json.loads(raw or "null")
                if (not isinstance(values, dict) or values.keys() != US_FEE_FIELDS
                        or any(type(v) not in (int, float) for v in values.values())):
                    raise ValueError
                cache[raw] = AppSettings.model_validate(values)
            except (ValueError, TypeError) as exc:
                if required is not None:
                    raise ReviewConflict("下游成交缺少可核對的歷史手續費率，未沖銷。") from exc
                raise InconsistentFill("成交費率紀錄異常，請核對帳務。") from exc
        versions[row["id"]] = cache[raw]
    return versions


def reversal_fee_schedule(db, order, snap):
    """Price later fills against their original fee contracts on both sides of the undo."""
    original = {f["id"]: f for f in snap.get("pre_order_fills", [])}
    months = {r["created_at"][:7] for r in db.list_order_fills(order.id)}
    rows = db.us_fee_rows(months)
    snapshots = snap.get("pre_downstream", {})
    # Cost-only changes retain the original sale fees. reverse_related_sales
    # requires the exact order and every fill to match the recorded snapshot.
    captured_sales = {sale["id"] for sale in snap.get("affected_sell_orders", [])
                      if "post_order" in sale and "order_fills" in sale}
    # Only the preceding monthly volume can change another order's fee.
    affected = set()
    delta = {}
    restored = []
    for row in rows:
        month, fid, oid = row["created_at"][:7], row["id"], row["order_id"]
        if oid == order.id:
            prior = original.get(fid)
            delta[month] = cents(delta.get(month, 0), -row["notional_usd"],
                                 prior["notional_usd"] if prior else 0)
            if prior:
                restored.append({**row, **prior})
        else:
            restored.append(row)
            if delta.get(month) and fid:
                affected.add(oid)
    if not affected:
        return {}
    versions = fee_versions(rows, required=affected)
    settings = db.get_settings()
    before = us_fee_timeline(rows, settings, versions=versions)
    after = us_fee_timeline(restored, settings, versions=versions)
    changes = {}
    for oid in after:
        if oid not in affected:
            continue
        # The undo restores a snapshotted order before applying this schedule.
        # A newly inserted execution can change the target even for an old order.
        restored_fee = before[oid]
        if oid in snapshots:
            prior = snapshots[oid]
            restored_fee = (prior["order"]["booked_fee_usd"],
                            {f["id"]: f["fee_usd"] for f in prior["order_fills"]})
        elif oid in captured_sales and before[oid] == after[oid]:
            continue
        other = db.get_order_by_id(oid)
        if not other or not db.booked_fills_match(other):
            raise ReviewConflict(INCOMPLETE)
        fees = {r["id"]: r["fee_usd"] for r in db.list_order_fills(oid)}
        if (other.booked_fee_usd, fees) != before[oid] or other.manually_filled or other.manual_fill_reversed:
            raise ReviewConflict("下游委託的入帳手續費與歷史費率不符，未沖銷。")
        if restored_fee != after[oid]:
            if other.fee_manually_verified:
                raise ReviewConflict("沖銷會變更下游已人工核定的手續費，請先核對帳本。")
            changes[oid] = after[oid]
    return changes


def restore_downstream(db, conn, snap, now, note):
    """Unwind in reverse application order. Any intervening change aborts the outer transaction."""
    before, after = snap["pre_downstream"], snap["post_downstream"]
    if list(before) != list(after):
        raise InconsistentFill(INCOMPLETE)
    for oid in reversed(after):
        prior, post = before[oid], after[oid]
        current = db.get_order_by_id(oid)
        if not current or oid != prior["order"]["id"]:
            raise ReviewConflict(STALE)
        state = fee_state(db, current)
        if any(state[k] != post[k] for k in ("order", "order_fills", "owner")):
            raise ReviewConflict("下游委託、成交或持倉已變更，未沖銷。請重新核對帳本。")
        old = OrderRecord.model_validate(prior["order"])
        cash = cents(post["broker_cash_usd"], -prior["broker_cash_usd"])
        skim = cents(post["skimmed_cash_pool_usd"], -prior["skimmed_cash_pool_usd"])
        if (old.filled_quantity != current.filled_quantity or old.notional_usd != current.notional_usd
                or cents(cash, skim) != cents(old.booked_fee_usd, -current.booked_fee_usd)):
            raise InconsistentFill(INCOMPLETE)
        reverse_cashflows(db, conn, current, post, now, note)
        reverse_related_sales(db, current, post)
        restore_manual_sales(db, conn, {"pre_sales": prior["sales"], "post_sales": post["sales"]}, now)
        restore_executions(db, conn, current, {
            "pre_order": prior["order"], "pre_order_fills": prior["order_fills"],
            "post_order_fills": post["order_fills"],
        })
        if not db.booked_fills_match(old):
            raise InconsistentFill(INCOMPLETE)
        db.save_order(old)
        _restore_fee_owner(conn, prior["owner"], post["owner"])
        pools = db.get_pools()
        undo_pool_delta(pools, cash, skim)
        db.save_pools(pools)


def restore_executions(db, conn, order, snap):
    """Restore in place so a later buy-cost replay observes the same chronological rowids."""
    pre = snap["pre_order"]
    rows = db.list_order_fills(order.id)
    if not db.booked_fills_match(order):
        raise InconsistentFill(INCOMPLETE)
    if "post_order_fills" in snap:
        expected = snap["post_order_fills"]
        actual = execution_snapshot(db, order.id)
        # Snapshots written before raw sequences were exposed did not include this key.
        if expected and all("deal_seq" not in r for r in expected):
            for row in actual:
                row.pop("deal_seq", None)
        if actual != expected:
            raise InconsistentFill(INCOMPLETE)
    db.delete_order_fills_above(order.id, pre["filled_quantity"])
    if "pre_order_fills" not in snap:
        return
    prior = snap["pre_order_fills"]
    retained = [r for r in rows if r["cum_filled_qty"] <= pre["filled_quantity"]]
    if len(prior) != len(retained):
        raise InconsistentFill(INCOMPLETE)
    for before, current in zip(prior, retained):
        if any(current[k] != before[k] for k in (
            "id", "order_id", "symbol", "action", "delta_qty", "cum_filled_qty", "owned_qty", "excess_qty",
        )):
            raise InconsistentFill(INCOMPLETE)
        raw = ledger_raw(before["excess_cash_delta"])
        if not valid_attribution({**before, "excess_cash_delta": raw}):
            raise InconsistentFill(INCOMPLETE)
        if conn.execute(
            "UPDATE order_fills SET fill_price=?, notional_usd=?, fee_usd=?, excess_cash_delta=? WHERE id=?",
            (before["fill_price"], before["notional_usd"], before["fee_usd"], raw, current["id"]),
        ).rowcount != 1:
            raise InconsistentFill(INCOMPLETE)


def reverse_cashflows(db, conn, order, snap, now, note):
    """Reverse every ledger row separately, including principal-only overfills and price corrections."""
    extra_qty = 0
    extra_gross = extra_fee = 0
    for row in snap["recorded_cashflows"]:
        entry = CashflowEntry.model_validate(row)
        saved = conn.execute("SELECT data FROM cashflow_ledger WHERE id=?", (entry.id,)).fetchone()
        if not saved or CashflowEntry.model_validate_json(saved[0]) != entry or entry.symbol != order.symbol:
            raise InconsistentFill(INCOMPLETE)
        if "超額賣出補帳" in entry.tier_label or entry.tier_label == "超額賣出校正":
            if (entry.realized_profit_usd or entry.profit_skimmed_usd or entry.profit_compounded_usd
                    or entry.principal_returned_usd != cents(entry.gross_proceeds_usd, -entry.fee_usd)):
                raise InconsistentFill(INCOMPLETE)
            extra_qty += entry.shares_sold
            extra_gross = cents(extra_gross, entry.gross_proceeds_usd)
            extra_fee = cents(extra_fee, entry.fee_usd)
        for field in ("shares_sold", "gross_proceeds_usd", "fee_usd", "realized_profit_usd",
                      "principal_returned_usd", "profit_skimmed_usd", "profit_compounded_usd"):
            setattr(entry, field, -getattr(entry, field))
        entry.id = f"cf-{uuid.uuid4().hex[:8]}"
        label = "自組ETF人工補登沖銷" if order.leg_type == "custom_etf" else (
            "人工補登沖銷（還原均價校正）" if order.action == "BUY" else "人工補登沖銷"
        )
        entry.tier_label = label + (f"：{note}" if note else "")
        entry.created_at = now
        db.save_ledger_entry(entry)
    if "revision_id" in snap:
        def excess_total(rows):
            parts = [excess_amounts(r["notional_usd"], r["fee_usd"], r["excess_qty"], r["delta_qty"]) for r in rows]
            return sum(r["excess_qty"] for r in rows), sum(p[0] for p in parts), sum(p[1] for p in parts)

        q0, g0, f0 = excess_total(snap["pre_order_fills"])
        executions = db.list_order_fills(order.id)
        q1, g1, f1 = excess_total(executions)
        if (extra_qty, extra_gross, extra_fee) != (q1 - q0, cents(g1, -g0), cents(f1, -f0)):
            raise InconsistentFill(INCOMPLETE)
        if snap["delta_qty"] and (extra_qty != snap["excess_qty"]
                                  or executions[-1]["excess_cash_delta"] != ledger_raw(snap["excess_cash_delta"])):
            raise InconsistentFill(INCOMPLETE)
        _, basis, _, _ = owner_amounts(order, snap, "pre")
        _, final_basis, _, _ = owner_amounts(order, snap, "post")
        realized = cents(snap["delta_broker_cash_usd"], snap["delta_skimmed_pool_usd"], final_basis, -basis,
                         -extra_gross, extra_fee)
        if order.leg_type == "spot" or not order.bot_id:
            if realized != snap["delta_manual_realized_pnl_usd"] or snap["delta_skimmed_pool_usd"]:
                raise InconsistentFill(INCOMPLETE)
        else:
            rows = snap["recorded_cashflows"]
            if (realized != cents(*(r["realized_profit_usd"] for r in rows))
                    or snap["delta_skimmed_pool_usd"] != cents(*(r["profit_skimmed_usd"] for r in rows))):
                raise InconsistentFill(INCOMPLETE)
    return extra_qty, extra_gross, extra_fee
