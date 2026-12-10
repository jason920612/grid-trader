#!/usr/bin/env python3
"""M2 cross-language SQLite + Pydantic round trip: Python writes, C++ reads EVERYTHING and writes it all back,
Python re-validates every row with the real Pydantic models.

1. In a temporary directory the REAL backend/database.py + models.py + secrets_store.py (+ KBarHistoryStore) build a
   seed data dir covering all 12 ledger tables: US and TW bots (tranches, take-profit tiers, ETF basket legs, ETF
   bot constituents), raw legacy rows (semi_auto, pending_approval, ints in float fields, missing optional keys,
   unknown keys), orders / fills / cashflow ledger / manual positions + realized PnL / custom ETF / compensation
   queue (queued, processing, legacy resting_limit, finished) / legacy pending signals / settings / pools /
   idempotency results / stock splits, a Python-encrypted secrets file, a kill-latch marker and the K-bar cache.
2. `gt_db_roundtrip roundtrip` (C++) reads every table through the typed codecs, deletes and re-inserts everything,
   re-encrypts the secrets file with a fresh nonce, reads Python's marker + idempotency result and writes its own.
3. Every row is re-validated with Pydantic (0 errors required) and compared field by field with the seed:
   0 semantic differences required.  The fixed-point contract: a float field equals the seed value rounded
   HALF-EVEN (on its shortest repr, i.e. Decimal(repr(x))) to 4 decimals (prices / amounts: Px / Money) or 8
   decimals (percentages / ratios / weights / fractional quantities: Ratio); every other value is identical.
4. Fresh C++ files must have the same sqlite_master (DDL text byte for byte) as fresh Python files, and a secrets
   store that cannot be decrypted must never be overwritten by C++.

Run: python backend_cpp/tools/parity/db_roundtrip.py [--tool PATH/gt_db_roundtrip]   (re-execs with backend/.venv)
Nothing under data/, APIKEY/, certs/ or .env is read; all GRIDTRADER_* environment variables are cleared.
"""
import decimal
import json
import os
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
BACKEND_CPP = os.path.dirname(os.path.dirname(HERE))
REPO = os.path.dirname(BACKEND_CPP)


def _ensure_interpreter():
    try:
        import pydantic  # noqa: F401
        return
    except ImportError:
        pass
    if os.environ.get("GT_ROUNDTRIP_REEXEC"):
        raise SystemExit("db_roundtrip: pydantic unavailable even in backend/.venv")
    for cand in (os.path.join(REPO, "backend", ".venv", "Scripts", "python.exe"),
                 os.path.join(REPO, "backend", ".venv", "bin", "python")):
        if os.path.isfile(cand):
            env = dict(os.environ, GT_ROUNDTRIP_REEXEC="1")
            raise SystemExit(subprocess.call([cand, "-B", os.path.abspath(__file__)] + sys.argv[1:], env=env))
    raise SystemExit("db_roundtrip: needs pydantic (backend/.venv not found)")


_ensure_interpreter()
for _k in [k for k in os.environ if k.startswith("GRIDTRADER_")]:
    del os.environ[_k]
sys.path.insert(0, REPO)

from backend import models as M  # noqa: E402
from backend.brokers.free_market_data import KBarHistoryStore  # noqa: E402
from backend.database import Database  # noqa: E402
from backend.secrets_store import SecretsStore  # noqa: E402

D = decimal.Decimal
RATIO_FIELDS = {
    "weight_pct", "drop_pct", "distance_pct", "immediate_cap_pct", "target_weight_pct", "target_profit_pct",
    "trailing_drop_pct", "sell_ratio_pct", "tranche_weights", "buy_drops_pct", "tp1_pct", "tp2_pct",
    "trailing_stop_pct", "skim_ratio_pct", "slippage_limit_pct", "max_chase_pct", "max_drop_pct",
    "last_fractional_qty", "acknowledged_fractional_qty", "core_stock_target_pct", "emergency_reserve_target_pct",
    "wide_grid_target_pct", "fee_rate_pct", "overflow_fee_rate_pct", "taf_fee_per_share_usd",
    "sec_fee_rate_per_million", "tw_fee_discount", "tw_stock_tax_rate_pct", "tw_etf_tax_rate_pct",
    "max_buy_gap_chase_pct", "max_sell_gap_drop_pct", "proximity_stage_pct", "proximity_withdraw_pct",
    "approach_alert_pct", "velocity_threshold_pct", "velocity_window_minutes", "velocity_reversal_pct",
    "velocity_cooldown_minutes", "buy_cash_buffer_pct", "ratio",
}
MODELS = {
    "bots": M.BotConfig, "pending_signals": M.PendingSignal, "orders": M.OrderRecord,
    "cashflow_ledger": M.CashflowEntry, "manual_positions": M.ManualPosition, "custom_etfs": M.CustomETF,
    "manual_realized_pnl": M.ManualRealizedPnLEntry, "compensation_queue": M.QueuedCompensationOrder,
}
TABLES = ("bots", "pending_signals", "orders", "order_fills", "cashflow_ledger", "kv_store", "manual_positions",
          "custom_etfs", "manual_realized_pnl", "compensation_queue", "stock_splits", "stock_split_sync")
STATS = {"rows": 0, "values": 0, "quantized": 0, "errors": [], "diffs": []}
NOW = "2026-12-04T15:30:00.123456+00:00"


# ------------------------------------------------------------------------------------------------- seeding
def tranche(i, w, drop, trig, alloc, planned, status="waiting", **kw):
    return M.TrancheState(index=i, weight_pct=w, drop_pct=drop, trigger_price=trig, allocated_usd=alloc,
                          planned_shares=planned, status=status, **kw)


def tier(t, label, ratio, status="waiting", **kw):
    return M.TakeProfitTierState(tier=t, label=label, sell_ratio_pct=ratio, status=status, **kw)


def seed_us(db):
    leg = M.ETFBasketLeg(symbol="NVDA", name_zh="輝達", target_weight_pct=33.33, est_price=181.123456,
                         est_cost_usd=0.1 + 0.2, planned_shares=7, filled_shares=3, filled_value_usd=543.37,
                         attempts=2, last_error="band", halt_reason="", user_hold_date="2026-12-03")
    bot = M.BotConfig(
        id="bot-us-1", name="SMH 寬網格 #1", symbol="SMH", broker_mode="shioaji_live", status="holding",
        budget_usd=19272.0, tranche_weights=[25.0, 31.0, 44.0], buy_drops_pct=[0.0, 10.0, 20.5],
        tp1_pct=18.0, tp2_pct=30.0, trailing_stop_pct=9.0, skim_ratio_pct=70.0, slippage_limit_pct=0.3,
        reference_high=671.83, t1_anchor_price=449.22, total_shares=11, avg_cost=612.3333333333334,
        total_cost_basis=6735.666666666667, trailing_high_price=0.0, cycle_count=2, realized_profit_usd=12.340000000000002,
        skimmed_profit_usd=8.638, fees_paid_usd=5.39, consecutive_rejects=1, last_reject_reason="價格超出漲跌幅",
        last_reject_category="out_of_price_band", reject_backoff_until="2026-12-05T14:00:00+00:00",
        tranches=[tranche(1, 25.0, 0.0, 449.22, 4818.0, 10, "filled", filled_shares=10, fill_price=449.21,
                          filled_at=NOW, immediate_cap_pct=2.0, immediate_anchor_price=449.22,
                          immediate_anchor_date="2026-12-04"),
                  tranche(2, 31.0, 10.0, 404.298, 5974.32, 14, "submitted", staged_order_id="ord-1", staged_at=NOW,
                          distance_pct=11.111111111, etf_legs=[leg], etf_basket_id="bk-1", etf_fired_nav=101.234567),
                  tranche(3, 44.0, 20.5, 357.13, 8479.68, 23, "unknown")],
        tp_tiers=[tier(1, "TP1 +18%", 30.0, "armed", target_profit_pct=18.0, target_price=722.55, planned_shares=3),
                  tier(2, "TP2 +30%", 30.0, target_profit_pct=30.0, target_price=796.03, planned_shares=3),
                  tier(3, "移動停利", 40.0, "exiting", trailing_drop_pct=9.0, planned_shares=5, reprice_attempts=2,
                       reprice_anchor_price=700.05, pending_reprice=True, reprice_et_date="2026-12-04",
                       exit_active=True)],
        idempotency_key="idem-bot-us-1",
        # M2 red-team P1-7: Phase 19/20 fields with NON-default values (a codec that drops them must fail)
        pause_reason="corporate_action", disposition_buy_hold=True)
    db.save_bot(bot)
    etf_bot = M.BotConfig(
        id="bot-us-etf", name="自組 ETF 機器人", symbol="AIX", broker_mode="shioaji_live", budget_usd=5000.5,
        custom_etf_id="etf-1", total_shares=9, total_cost_basis=1500.25,
        etf_constituents=[M.BotETFConstituent(symbol="nvda ", target_weight_pct=0.0, shares=0),
                          M.BotETFConstituent(symbol="AMD", target_weight_pct=66.666, shares=9, avg_cost=166.6944,
                                              total_cost_basis=1500.25, realized_pnl_usd=-3.21, fees_paid_usd=0.75)],
        is_paused=True)
    db.save_bot(etf_bot)
    o1 = M.OrderRecord(id="ord-1", broker_order_id="B-0001", broker_type="shioaji_live", bot_id="bot-us-1",
                       bot_name="SMH 寬網格 #1", leg_type="tranche", leg_index=2, cycle_count=2, symbol="SMH",
                       action="BUY", quantity=14, filled_quantity=3, cum_filled_value_usd=1212.87, booked_fee_usd=0.97,
                       limit_price=404.29, fill_price=404.29, tentative_fill_price=True, notional_usd=5660.06,
                       fee_usd=4.528048, status="partially_filled", submitted_et_date="2026-12-04",
                       effective_et_date="2026-12-04", last_fractional_qty=0.123456789, note="首筆", created_at=NOW,
                       updated_at=NOW, idempotency_key="idem-ord-1", user_cancel_requested=True)
    o2 = M.OrderRecord(id="ord-2", broker_order_id="", broker_type="shioaji_live", symbol="SPCX", action="SELL",
                       order_type="MKT", tif="ATC", quantity=5, limit_price=0.0001, notional_usd=0.0005, fee_usd=0.0,
                       status="needs_review", leg_type="spot", manual_fill_snapshot_json='{"a": 1}',
                       created_at="2026-12-03T10:00:00+00:00")
    o3 = M.OrderRecord(id="ord-3", broker_order_id="B-0003", broker_type="shioaji_live", comp_id="comp-q",
                       symbol="TSLA", action="SELL", quantity=2, filled_quantity=2, limit_price=414.5,
                       fill_price=414.51, notional_usd=829.02, fee_usd=0.67, status="filled",
                       booked_realized_profit_usd=33.3, booked_skimmed_profit_usd=23.31,
                       created_at="2026-11-30T15:00:00+00:00")
    for o in (o1, o2, o3):
        db.save_order(o)
    db.record_order_fill("ord-1", "B-0001", "SMH", "BUY", 3, 3, 404.29, 1212.87, 0.97, created_at=NOW)
    db.record_order_fill("ord-3", "B-0003", "TSLA", "SELL", 2, 2, 414.51, 829.02, 0.67,
                         created_at="2026-11-30T15:01:00+00:00")
    db.save_ledger_entry(M.CashflowEntry(
        id="cf-1", bot_id="bot-us-1", bot_name="SMH 寬網格 #1", symbol="SMH", cycle_count=1, tier_label="TP1",
        shares_sold=3, avg_cost=612.3333333333334, sell_price=722.55, gross_proceeds_usd=2167.65, fee_usd=1.73,
        realized_profit_usd=328.92, principal_returned_usd=1837.0, profit_skimmed_usd=230.244,
        profit_compounded_usd=98.676, created_at=NOW))
    db.save_manual_position(M.ManualPosition(symbol="tsla", shares=7, avg_cost=401.428571, total_cost_basis=2810.0,
                                             realized_pnl_usd=33.3))
    db.save_manual_realized_pnl(M.ManualRealizedPnLEntry(
        id="mp-1", order_id="ord-3", symbol="tsla", shares_sold=2, avg_cost=397.85, sell_price=414.51,
        gross_proceeds_usd=829.02, fee_usd=0.67, realized_pnl_usd=32.649999999999999, created_at=NOW))
    etf = M.CustomETF(
        id="etf-1", ticker="aix", name="AI 基建", theme_label="AI", broker_mode="shioaji_live", slippage_limit_pct=0.35,
        constituents=[M.CustomETFConstituent(symbol="NVDA", target_weight_pct=33.333, shares=3, avg_cost=181.12,
                                             total_cost_basis=543.36),
                      M.CustomETFConstituent(symbol="AMD", target_weight_pct=66.667, shares=0)],
        base_nav=100.0, base_prices={"NVDA": 181.123456, "AMD": 166.66666666666666}, base_prices_date="2026-12-01",
        base_prices_dates={"NVDA": "2026-12-01", "AMD": "2026-12-01"}, base_prices_sources={"NVDA": "yahoo"},
        realized_pnl_usd=1.005, fees_paid_usd=0.43, idempotency_key="idem-etf-1")
    db.save_custom_etf(etf)
    comps = [
        M.QueuedCompensationOrder(id="comp-q", source="spot", symbol="TSLA", action="BUY", leg_type="spot",
                                  quantity=3, budget_cap_usd=1250.0, original_trigger_price=414.0, reason="盤後下單",
                                  intent_id="it-1", intent_days_used=1, intent_max_days=5, cap_mode="ref_plus_pct",
                                  rolled_order_ids=["o-a", "o-b"], max_buy_limit_price=422.28,
                                  target_et_date="2026-12-05", created_at="2026-12-04T01:00:00+00:00",
                                  intent_origin_date="2026-12-01", wait_code="t1_locked"),
        M.QueuedCompensationOrder(id="comp-p", source="bot", bot_id="bot-us-1", symbol="SMH", action="SELL",
                                  leg_type="tp_tier", leg_index=3, is_trailing_stop=True, quantity=5,
                                  original_trigger_price=700.05, min_sell_floor_price=650.0, status="processing",
                                  reason="停利", planned_exec_qty=5, etf_trade_action="SELL",
                                  created_at="2026-12-04T02:00:00+00:00"),
    ]
    for i in range(3):
        comps.append(M.QueuedCompensationOrder(
            id="comp-done-%d" % i, source="custom_etf", custom_etf_id="etf-1", symbol="NVDA", action="BUY",
            leg_type="custom_etf", quantity=1 + i, original_trigger_price=180.5 + i / 3, status="executed",
            reason="done", resolved_at=NOW, created_at="2026-12-0%dT00:00:00+00:00" % (1 + i)))
    for c in comps:
        db.save_compensation_order(c)
    db.save_signal(M.PendingSignal(
        id="sig-1", bot_id="bot-us-1", bot_name="SMH", symbol="SMH", action="BUY", leg_type="tranche", leg_index=2,
        reason="legacy", quantity=14, trigger_price=404.298, limit_price=405.51, estimated_notional=5677.14,
        estimated_fee=4.54, status="expired", created_at="2026-01-01T00:00:00+00:00", resolved_at=NOW))
    pools = M.PoolAllocation(total_capital_usd=77089.123456, emergency_cash_usd=23127.0, broker_cash_usd=53962.555555,
                             skimmed_cash_pool_usd=230.244, sgov_parked_usd=0.1 + 0.2)
    db.save_pools(pools, confirm_balance=True)
    db.save_idempotency_result("py-idem-key-0001", {"order_id": "ord-1", "ok": True, "note": "首筆"})
    s = db.get_settings()
    s.account_label = "美股實盤 · 主帳"
    s.fee_rate_pct = 0.0625
    s.taf_fee_per_share_usd = 0.000166
    s.velocity_window_minutes = 7.25
    s.shioaji_api_key = "PY-LIVE-KEY-測試"
    s.shioaji_secret_key = "PY-LIVE-SECRET"
    s.kill_switch = True
    db.save_settings(s)


def seed_tw(db):
    db.save_bot(M.BotConfig(
        id="bot-tw-1", name="0050 寬網格", symbol="0050", broker_mode="shioaji_tw_live", budget_usd=300000.0,
        total_shares=1500, avg_cost=195.35, total_cost_basis=293025.0, status="monitoring",
        tranches=[tranche(1, 25.0, 0.0, 195.0, 75000.0, 384, "filled", filled_shares=384, fill_price=195.35),
                  tranche(2, 31.0, 10.0, 175.5, 93000.0, 529)],
        tp_tiers=[tier(1, "TP1", 30.0, target_profit_pct=18.0, target_price=230.5, planned_shares=450)]))
    db.save_order(M.OrderRecord(id="tw-ord-1", broker_order_id="TW-1", broker_type="shioaji_tw_live",
                                bot_id="bot-tw-1", symbol="0050", action="BUY", tif="ROD", quantity=1384,
                                filled_quantity=1384, limit_price=195.35, fill_price=195.35, notional_usd=270364.4,
                                fee_usd=77.05, status="filled", created_at=NOW))
    db.record_order_fill("tw-ord-1", "TW-1", "0050", "BUY", 1000, 1000, 195.35, 195350.0, 55.67, created_at=NOW)
    db.record_order_fill("tw-ord-1", "TW-1", "0050", "BUY", 384, 1384, 195.35, 75014.4, 21.38, created_at=NOW)
    db.save_pools(M.PoolAllocation(total_capital_usd=1000000.0, emergency_cash_usd=300000.0,
                                   broker_cash_usd=406975.0, version=3), confirm_balance=False)
    db.merge_stock_splits("NVDA", [("2024-06-10", 10.0), ("2021-07-20", 4.0)], "2026-12-04")
    db.merge_stock_splits("SPCX", [("2025-01-02", 1 / 3)], "2026-12-03")


def seed_raw_legacy(path):
    conn = sqlite3.connect(path)
    legacy_bot = {"id": "bot-legacy", "name": "legacy", "symbol": "QQQM", "execution_mode": "semi_auto",
                  "budget_usd": 5000, "trailing_armed": True, "status": "paused", "is_paused": False,
                  "tranches": [{"index": 1, "weight_pct": 100, "drop_pct": 0, "trigger_price": 270, "allocated_usd": 5000,
                                "planned_shares": 18, "status": "pending_approval"}],
                  "tp_tiers": [{"tier": 3, "label": "trail", "sell_ratio_pct": 100, "status": "pending_approval"},
                               {"tier": 1, "label": "tp1", "sell_ratio_pct": 50, "status": "pending_approval"}],
                  "legacy_extra_field": {"ignored": True}}
    conn.execute("INSERT INTO bots(id, symbol, status, data, created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?)",
                 ("bot-legacy", "QQQM", "paused", json.dumps(legacy_bot), "2025-01-01T00:00:00+00:00", "2025-01-01T00:00:00+00:00"))
    legacy_comp = {"id": "comp-legacy", "source": "spot", "symbol": "QQQM", "action": "SELL", "leg_type": "spot",
                   "quantity": 4, "original_trigger_price": 271, "reason": "舊版鎖價", "execution_mode": "semi_auto",
                   "status": "resting_limit", "resting_limit_price": 275.5}
    conn.execute("INSERT INTO compensation_queue(id, symbol, status, data, created_at) VALUES (?, ?, ?, ?, ?)",
                 ("comp-legacy", "QQQM", "resting_limit", json.dumps(legacy_comp, ensure_ascii=False), "2025-02-02T00:00:00+00:00"))
    conn.commit()
    conn.close()


def seed(tmp):
    cfg = os.path.join(tmp, "grid_trader.db")
    seed_us(Database(cfg, fixed_mode="shioaji_live"))
    seed_tw(Database(cfg, fixed_mode="shioaji_tw_live"))
    paper = Database(cfg, fixed_mode="paper")
    paper.get_pools()
    seed_raw_legacy(os.path.join(tmp, "grid_trader_shioaji_live.db"))
    with open(os.path.join(tmp, ".emergency_kill_latch_shioaji_tw_live.flag"), "w", encoding="utf-8") as fh:
        fh.write("kill_switch=1\nts=%s\n" % NOW)  # strategy_engine.write_kill_latch_marker format
    store = KBarHistoryStore(os.path.join(tmp, "market_kbar_cache.sqlite3"))
    store.save("US", "SMH", [M.KBar(time="2026-12-0%d" % d, open=449.2 + d, high=455.123456, low=440.1, close=450.0 + d / 3,
                                     volume=1000 * d) for d in range(1, 4)], source="yahoo",
               fetched_market_date="2026-12-03", latest_split_date="2024-06-10")
    store.save("TW", "0050", [M.KBar(time="2026-12-02", open=195.0, high=196.5, low=194.0, close=195.35, volume=12345)],
               source="finmind", fetched_market_date="2026-12-02")
    store.close()


# ------------------------------------------------------------------------------------------------ snapshot
def table_rows(path, table):
    conn = sqlite3.connect(path)
    conn.row_factory = sqlite3.Row
    try:
        return [dict(r) for r in conn.execute("SELECT rowid AS _rowid_, * FROM %s ORDER BY rowid" % table)]
    finally:
        conn.close()


def snapshot(tmp):
    snap = {}
    for name in sorted(os.listdir(tmp)):
        if not (name.startswith("grid_trader") and name.endswith(".db")):
            continue
        path = os.path.join(tmp, name)
        for t in TABLES:
            rows = []
            for r in table_rows(path, t):
                if t in MODELS:
                    raw = json.loads(r["data"])
                    if r.get("id") not in LEGACY_IDS:
                        # P1-7: the RAW stored JSON (key set + values) - model_dump would re-fill a dropped field
                        # with its default and hide the loss.  Legacy rows are normalized on purpose (checked below).
                        r["_raw"] = raw
                    try:
                        r["data"] = MODELS[t].model_validate_json(r["data"]).model_dump(mode="python")
                    except Exception as exc:  # noqa: BLE001
                        STATS["errors"].append("%s/%s rowid=%s: %s" % (name, t, r["_rowid_"], exc))
                elif t == "kv_store" and r["key"] == "pools":
                    try:
                        r["value"] = M.PoolAllocation.model_validate_json(r["value"]).model_dump(mode="python")
                    except Exception as exc:  # noqa: BLE001
                        STATS["errors"].append("%s/pools: %s" % (name, exc))
                rows.append(r)
            snap["%s/%s" % (name, t)] = rows
    # KBarHistoryStore replaces a symbol's rows wholesale (rowids carry no meaning there): compare by primary key.
    kpath = os.path.join(tmp, "market_kbar_cache.sqlite3")
    for t, key in (("kbar_history", ("market", "symbol", "time")), ("kbar_history_meta", ("market", "symbol"))):
        rows = [{k: v for k, v in r.items() if k != "_rowid_"} for r in table_rows(kpath, t)]
        snap["kbar/" + t] = sorted(rows, key=lambda r: tuple(r[k] for k in key))
    return snap


def decimals_for(path):
    leaf = [p for p in path if isinstance(p, str)]
    return 8 if leaf and leaf[-1] in RATIO_FIELDS else 4


def same(before, after, path):
    STATS["values"] += 1
    if isinstance(before, dict) and isinstance(after, dict):
        if set(before) != set(after):
            STATS["diffs"].append("%s: keys %s != %s" % ("/".join(map(str, path)), sorted(before), sorted(after)))
            return
        for k in before:
            same(before[k], after[k], path + [k])
        return
    if isinstance(before, list) and isinstance(after, list):
        if len(before) != len(after):
            STATS["diffs"].append("%s: list length %d != %d" % ("/".join(map(str, path)), len(before), len(after)))
            return
        for i, (b, a) in enumerate(zip(before, after)):
            same(b, a, path + [i])
        return
    if isinstance(before, float) and not isinstance(before, bool) and isinstance(after, (int, float)) \
            and not isinstance(after, bool):
        dp = decimals_for(path)
        expected = D(repr(before)).quantize(D(1).scaleb(-dp), rounding=decimal.ROUND_HALF_EVEN)
        if expected != D(repr(before)):
            STATS["quantized"] += 1
        if D(repr(float(after))) != expected:
            STATS["diffs"].append("%s: %r -> %r (expected %s at %d dp)" % ("/".join(map(str, path)), before, after,
                                                                          expected, dp))
        return
    if type(before) is not type(after) or before != after:
        STATS["diffs"].append("%s: %r != %r" % ("/".join(map(str, path)), before, after))


LEGACY_IDS = {"bot-legacy", "comp-legacy"}
P1_7_FIELDS = (("bots", "bot-us-1", "pause_reason", "corporate_action"), ("bots", "bot-us-1", "disposition_buy_hold", True),
               ("orders", "ord-1", "user_cancel_requested", True),
               ("compensation_queue", "comp-q", "intent_origin_date", "2026-12-01"),
               ("compensation_queue", "comp-q", "wait_code", "t1_locked"))
CPP_WRITTEN_KV = {"idem:cpp-idem-key-0002"}  # written by the tool on purpose (checked separately)


def compare(before, after):
    for key in before:
        b_rows = before[key]
        a_rows = [r for r in after.get(key, []) if not (key.endswith("/kv_store") and r.get("key") in CPP_WRITTEN_KV)]
        STATS["rows"] += len(b_rows)
        if len(b_rows) != len(a_rows):
            STATS["diffs"].append("%s: %d rows -> %d rows" % (key, len(b_rows), len(a_rows)))
            continue
        for b, a in zip(b_rows, a_rows):
            same(b, a, [key, b.get("_rowid_")])


# ---------------------------------------------------------------------------------------------------- checks
def master(path):
    conn = sqlite3.connect(path)
    try:
        return sorted(tuple(r) for r in conn.execute("SELECT type, name, tbl_name, sql FROM sqlite_master"))
    finally:
        conn.close()


def run_tool(tool, *args, env=None):
    proc = subprocess.run([tool] + list(args), capture_output=True, text=True, encoding="utf-8", env=env, timeout=300)
    if proc.returncode != 0:
        raise SystemExit("gt_db_roundtrip %s failed (%d): %s %s" % (args[0], proc.returncode, proc.stdout, proc.stderr))
    return json.loads(proc.stdout.strip().splitlines()[-1])


def find_tool(argv):
    if "--tool" in argv:
        return argv[argv.index("--tool") + 1]
    for cand in (os.path.join(BACKEND_CPP, "build", "win-msvc", "gt_db_roundtrip.exe"),
                 "/tmp/gt_cpp_build/wsl-clang-san/gt_db_roundtrip", "/tmp/gt_cpp_build/linux-release/gt_db_roundtrip"):
        if os.path.isfile(cand):
            return cand
    raise SystemExit("db_roundtrip: gt_db_roundtrip not found (build it or pass --tool)")


def main():
    tool = find_tool(sys.argv)
    tmp = tempfile.mkdtemp(prefix="gt_rt_")
    checks = []
    try:
        seed(tmp)
        secrets_before = {sc: SecretsStore(tmp).load_all(sc) for sc in ("shioaji_live", "shioaji_tw_live", "paper")}
        enc_path = os.path.join(tmp, ".gridtrader_secrets.enc")
        with open(enc_path, "rb") as fh:
            enc_before = fh.read()
        before = snapshot(tmp)
        seeded_errors = list(STATS["errors"])
        report = run_tool(tool, "roundtrip", "--data-dir", tmp, "--write-kill-marker", "paper",
                          "--put-idem", "shioaji_live", "cpp-idem-key-0002")
        after = snapshot(tmp)
        compare(before, after)
        checks.append(("pydantic re-validation of every C++-written row", not STATS["errors"] and not seeded_errors))
        checks.append(("0 semantic differences (%d rows, %d values, %d quantized floats)"
                       % (STATS["rows"], STATS["values"], STATS["quantized"]), not STATS["diffs"]))
        tables_seen = {t for f in report["files"].values() for t, n in f.items() if n > 0}
        checks.append(("all 12 ledger tables populated and round-tripped (%d)" % len(tables_seen), len(tables_seen) == 12))
        checks.append(("K-bar cache round-tripped (%d symbols)" % report["kbar_symbols"], report["kbar_symbols"] == 2))
        secrets_after = {sc: SecretsStore(tmp).load_all(sc) for sc in secrets_before}
        with open(enc_path, "rb") as fh:
            enc_after = fh.read()
        checks.append(("secrets re-encrypted by C++ (fresh nonce) and identical for Python",
                       secrets_after == secrets_before and enc_after != enc_before
                       and secrets_after["shioaji_live"]["shioaji_api_key"] == "PY-LIVE-KEY-測試"))
        checks.append(("C++ read the Python secrets with the 4-level priority",
                       report["secrets_api_key_by_scope"]["shioaji_live"] == "PY-LIVE-KEY-測試"
                       and report["secrets_api_key_by_scope"]["paper"] == ""))
        # Python writes the marker in text mode (CRLF on Windows); only its presence is the signal.
        marker_ok = re.fullmatch(r"kill_switch=1\r?\nts=[^\r\n]+\r?\n",
                                 report["kill_markers_read"].get("shioaji_tw_live", "")) is not None
        with open(os.path.join(tmp, ".emergency_kill_latch_paper.flag"), "r", encoding="utf-8") as fh:
            cpp_marker = fh.read()
        checks.append(("kill-latch markers shared both ways", marker_ok and report.get("kill_marker_written") is True
                       and re.fullmatch(r"kill_switch=1\nts=\d{4}-\d\d-\d\dT[^\n]+\+00:00\n", cpp_marker) is not None))
        live = Database(os.path.join(tmp, "grid_trader.db"), fixed_mode="shioaji_live")
        checks.append(("idempotency results shared both ways",
                       report["idempotency_read"].get("shioaji_live") == {"order_id": "ord-1", "ok": True, "note": "首筆"}
                       and live.get_idempotency_result("cpp-idem-key-0002")
                       == {"writer": "gridtrader_cpp", "order_id": "ord-cpp-1", "ok": True}))
        raw_conn = sqlite3.connect(os.path.join(tmp, "grid_trader_shioaji_live.db"))
        legacy_raw = raw_conn.execute("SELECT data FROM bots WHERE id = 'bot-legacy'").fetchone()[0]
        comp_raw = raw_conn.execute("SELECT data FROM compensation_queue WHERE id = 'comp-legacy'").fetchone()[0]
        raw_conn.close()
        legacy = json.loads(legacy_raw)
        checks.append(("rows really re-encoded by C++ (legacy semi_auto / pending_approval normalized, unknown key dropped)",
                       legacy["execution_mode"] == "full_auto" and "legacy_extra_field" not in legacy
                       and [t["status"] for t in legacy["tp_tiers"]] == ["armed", "waiting"]
                       and legacy["is_paused"] is True and json.loads(comp_raw)["execution_mode"] == "full_auto"
                       and json.loads(comp_raw)["status"] == "resting_limit"))
        raw_conn = sqlite3.connect(os.path.join(tmp, "grid_trader_shioaji_live.db"))
        p17 = []
        for table, rid, field, want in P1_7_FIELDS:
            row = raw_conn.execute("SELECT data FROM %s WHERE id = ?" % table, (rid,)).fetchone()
            p17.append(row is not None and json.loads(row[0]).get(field, "<missing>") == want)
        raw_conn.close()
        raw_rows = sum(1 for rows in after.values() for r in rows if "_raw" in r)
        checks.append(("P1-7: 5 non-default Phase 19/20 fields survive in the RAW C++-written JSON; raw key sets "
                       "identical (%d rows)" % raw_rows, all(p17) and raw_rows > 10 and not STATS["diffs"]))
        comps = [c.id for c in live.list_compensation_orders(limit=0)]
        checks.append(("Python still lists every live intent after the C++ rewrite",
                       {"comp-q", "comp-p", "comp-legacy"} <= set(comps)))
        # fresh schema parity
        fresh_cpp, fresh_py = os.path.join(tmp, "fresh_cpp"), os.path.join(tmp, "fresh_py")
        os.makedirs(fresh_cpp)
        os.makedirs(fresh_py)
        run_tool(tool, "fresh", "--data-dir", fresh_cpp)
        for acct in ("paper", "shioaji_tw_live"):
            Database(os.path.join(fresh_py, "grid_trader.db"), fixed_mode=acct)
        KBarHistoryStore(os.path.join(fresh_py, "market_kbar_cache.sqlite3")).close()
        same_master = all(master(os.path.join(fresh_cpp, f)) == master(os.path.join(fresh_py, f))
                          for f in ("grid_trader.db", "grid_trader_paper.db", "grid_trader_shioaji_tw_live.db",
                                    "market_kbar_cache.sqlite3"))
        checks.append(("fresh C++ files: sqlite_master identical to Python (12 tables + 4 indexes + 2 K-bar tables)",
                       same_master))
        # an undecryptable store is never overwritten
        locked = os.path.join(tmp, "locked")
        os.makedirs(locked)
        shutil.copy(enc_path, os.path.join(locked, ".gridtrader_secrets.enc"))
        env = dict(os.environ, GRIDTRADER_MASTER_KEY="definitely-the-wrong-master-key")
        res = run_tool(tool, "try-save-secret", "--data-dir", locked, env=env)
        with open(os.path.join(locked, ".gridtrader_secrets.enc"), "rb") as fh:
            untouched = fh.read() == enc_after
        checks.append(("undecryptable secrets store refused and left untouched",
                       res["refused"] is True and res["last_decrypt_failed"] is True and untouched))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    ok = all(passed for _, passed in checks)
    for name, passed in checks:
        print("  [%s] %s" % ("PASS" if passed else "FAIL", name))
    for e in STATS["errors"][:20]:
        print("  error: %s" % e)
    for d in STATS["diffs"][:40]:
        print("  diff: %s" % d)
    print("db_roundtrip: %s - %d checks, %d rows, %d values compared, %d floats quantized, %d errors, %d diffs"
          % ("OK" if ok else "FAIL", len(checks), STATS["rows"], STATS["values"], STATS["quantized"],
             len(STATS["errors"]), len(STATS["diffs"])))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
