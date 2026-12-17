"""Phase 19 independent red-team review (Wave 1 P0 + Wave 2 P1) — regression tests for every fixed finding.

Every scenario runs against NON-paper fake live brokers (TW live engine with a fake Shioaji-like adapter, or the
real `ShioajiTWBroker` driven by a fake Shioaji 1.8.0 API), never the paper simulator.
"""

from __future__ import annotations

import json
import logging
import types
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Optional

import pytest

import backend.engine.strategy_engine as se_mod
from backend.brokers.base import BrokerAccountBalance, BrokerOrderResult, BrokerPosition, DispositionInfo
from backend.brokers.paper import MarketDataProvider
from backend.brokers.shioaji_common import classify_place_order_exception
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.engine.account_manager import AccountManager
from backend.engine.corporate_actions import (
    classify_corporate_action,
    merge_ex_rights_schedules,
    parse_ex_rights_schedule,
)
from backend.engine.market_hours import (
    TW_TZ,
    decide_tw_market_open_state,
    get_tw_market_session,
    is_twse_trading_day,
    observed_twse_closures,
    register_observed_twse_closure,
    unregister_observed_twse_closure,
)
from backend.models import BrokerType, CreateBotRequest, OrderRecord, QueuedCompensationOrder, SpotOrderRequest
from backend.notifier import format_event_telegram_html
from backend.tests.test_phase19_p0_tw_shioaji import LIVE_TW, SIM_TW, _tw_broker
from backend.tests.test_phase19_p1_first_principles import (
    FRI,
    MON,
    TUE,
    WED,
    TWFake,
    _armed_tw_bot,
    _fill_all,
    _set_session,
    _tw_rig,
)
from backend.tests.test_taiwan_stock_and_subscriptions import _FakeContracts

MON_D = date(2026, 12, 7)


@pytest.fixture(autouse=True)
def _restore_clock_and_calendar(monkeypatch):
    monkeypatch.setattr(se_mod, "utc_now_iso", lambda: se_mod._utc_now().isoformat())
    orig = se_mod._utc_now
    yield
    se_mod._utc_now = orig
    for d in list(observed_twse_closures()):
        if d.year == 2026 and d.month == 12:
            unregister_observed_twse_closure(d)


def _at(day: str, hh: int, mm: int) -> datetime:
    y, m, d = (int(x) for x in day.split("-"))
    return datetime(y, m, d, hh, mm, tzinfo=TW_TZ).astimezone(timezone.utc)


class LiveTWFake(TWFake):
    """TWFake + the live-only hooks: open facts, stale 08:30 quotes, scripted rejections, liveness, timestamps."""

    def __init__(self, md: Any) -> None:
        super().__init__(md)
        self.healthy = True
        self.evidence = {"contract_fresh_today": True, "real_tick_after_open": False}
        self.snapshot: Optional[bool] = None
        self.stale_quotes = False
        self.reject_next: list[str] = []
        self.quote_ts: Optional[str] = None
        self.cancel_calls: list[str] = []

    def is_healthy(self) -> bool:
        return self.healthy

    def market_open_evidence(self):
        return dict(self.evidence)

    def probe_market_activity_today(self):
        return self.snapshot

    def get_quote(self, symbol: str):
        q = super().get_quote(symbol)
        upd: dict[str, Any] = {}
        if self.stale_quotes:
            upd.update(is_stale=True, rth_session_ready=False)
        if self.quote_ts:
            upd["timestamp"] = self.quote_ts
        return q.model_copy(update=upd) if upd else q

    def place_order(self, req):
        if self.reject_next:
            msg = self.reject_next.pop(0)
            self.seq += 1
            return BrokerOrderResult(broker_order_id="", status="rejected", fill_price=None, notional_usd=0.0, fee_usd=0.0, message=msg)
        return super().place_order(req)

    def cancel_order(self, broker_order_id: str):
        self.cancel_calls.append(broker_order_id)
        return super().cancel_order(broker_order_id)


def _live_rig(tmp_path: Path, price: float = 100.0):
    eng, db, md, _old = _tw_rig(tmp_path, price)
    fake = LiveTWFake(md)
    fake.limits["2330"] = (round(price * 0.9, 2), round(price * 1.1, 2))
    fake.refs["2330"] = price
    eng.broker = fake
    return eng, db, md, fake


def _queue_spot(eng, **kw) -> str:
    _set_session(eng, FRI, 14, 0)
    res = eng.place_spot_order(SpotOrderRequest(symbol="2330", **kw))
    assert res["queued"] is True
    return res["compensation"]["id"]


# =============================================================== P0-1 typhoon misjudgement


def test_p0_1_closed_needs_positive_snapshot_and_healthy_broker():
    t = datetime(2026, 12, 7, 9, 30, tzinfo=TW_TZ)
    # Disconnected / restarting broker: no contract, no snapshot answer -> never "closed"
    assert decide_tw_market_open_state(t, contract_fresh_today=False, real_tick_after_open=False, snapshot_today_activity=None) == "pending"
    assert decide_tw_market_open_state(datetime(2026, 12, 7, 9, 6, tzinfo=TW_TZ), contract_fresh_today=False,
                                       real_tick_after_open=False, snapshot_today_activity=False) == "closed"
    assert decide_tw_market_open_state(datetime(2026, 12, 7, 9, 6, tzinfo=TW_TZ), contract_fresh_today=True,
                                       real_tick_after_open=False, snapshot_today_activity=False) == "pending"


def test_p0_1_unhealthy_broker_never_closes_and_wrong_closure_is_reverted(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    fake.evidence = {"contract_fresh_today": False, "real_tick_after_open": False}
    fake.snapshot = False
    db.save_compensation_order(QueuedCompensationOrder(
        id="comp-tf", source="spot", leg_type="spot", symbol="2330", action="BUY", quantity=1000,
        original_trigger_price=100.0, max_buy_limit_price=100.0, reason="預約", target_et_date=MON,
        created_at="2026-12-04T08:00:00+00:00",
    ))
    se_mod._utc_now = lambda: _at(MON, 9, 6)
    fake.healthy = False  # broker reconnecting at 09:06
    assert eng._update_tw_market_open_facts() == []
    assert is_twse_trading_day(MON_D) and db.get_compensation_order("comp-tf").target_et_date == MON

    fake.healthy = True
    evs = eng._update_tw_market_open_facts()
    assert evs and evs[0]["event"] == "market_closure_observed"
    assert not is_twse_trading_day(MON_D) and db.get_compensation_order("comp-tf").target_et_date == TUE

    # A real (non-simtrade) print arrives later: the closure is reverted completely
    se_mod._utc_now = lambda: _at(MON, 9, 40)
    fake.evidence = {"contract_fresh_today": True, "real_tick_after_open": True}
    rec = eng._update_tw_market_open_facts()
    assert rec and rec[0]["event"] == "market_closure_recovered"
    assert is_twse_trading_day(MON_D) and eng._tw_open_states[MON] == "open"
    assert MON not in json.loads(db.get_config_kv("observed_twse_closures") or "[]")
    assert db.get_compensation_order("comp-tf").target_et_date == MON  # rolled reservation comes back to today
    assert "實際有開市" in format_event_telegram_html({**rec[0], "account_id": "shioaji_tw_live"})


def test_p0_1_persisted_closure_after_restart_is_reverted_by_snapshot(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    register_observed_twse_closure(MON_D)  # loaded from the KV after a restart, in-memory state empty
    eng._tw_open_states.clear()
    se_mod._utc_now = lambda: _at(MON, 10, 0)
    fake.evidence = {"contract_fresh_today": True, "real_tick_after_open": False}
    fake.snapshot = True
    eng._tw_open_probe_last_mono = -1e9
    evs = eng._update_tw_market_open_facts()
    assert evs and evs[0]["event"] == "market_closure_recovered" and is_twse_trading_day(MON_D)


# =============================================================== P0-2 08:30 reservations never failed


def test_p0_2_preopen_reservation_sent_with_stale_quote_and_pre_submit_error_keeps_intent(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    cid = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=100.0)
    _set_session(eng, MON, 8, 35)
    fake.stale_quotes = True  # 08:30 reality: the quote is still Friday's close
    eng.process_compensation_queue()
    assert [(r.action, r.limit_price) for r in fake.placed] == [("BUY", 100.0)]
    assert db.get_compensation_order(cid).status == "executed"

    # A pre-submit ValueError (e.g. quote / ledger not ready) re-queues with a 60 s retry, never `failed`
    cid2 = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=99.0)
    _set_session(eng, MON, 8, 36)
    orig = eng.preview_spot_order

    def _not_ready(*_a, **_k):
        raise ValueError("報價暫缺，尚未就緒")

    eng.preview_spot_order = _not_ready  # type: ignore[method-assign]
    n = len(fake.placed)
    eng.process_compensation_queue()
    item = db.get_compensation_order(cid2)
    assert item.status == "queued" and item.next_retry_at and "尚未送出委託" in item.resolution_note
    assert len(fake.placed) == n
    eng.preview_spot_order = orig  # type: ignore[method-assign]
    item.next_retry_at = None
    db.save_compensation_order(item)
    eng.process_compensation_queue()
    assert db.get_compensation_order(cid2).status == "executed"


# =============================================================== P0-3 zero-bot account freshness probe


def test_p0_3_market_open_evidence_probes_today_contract_without_bots(monkeypatch):
    b, api, _ = _tw_broker(monkeypatch, settings=LIVE_TW)
    today = b._today_tw_date_str()
    api.ensure_tw_contract("2330", ref=1000.0, limit_up=1100.0, limit_down=900.0).update_date = today
    b._contract_cache.clear()
    b._contract_update_date_seen = ""
    calls = {"n": 0}
    real_get = b._get_tw_contract

    def _spy(sym, **kw):
        calls["n"] += 1
        return real_get(sym, **kw)

    b._get_tw_contract = _spy  # type: ignore[method-assign]
    monkeypatch.setattr(ShioajiTWBroker, "_now_tw", staticmethod(lambda: datetime.now(TW_TZ).replace(hour=7, minute=50)))
    assert b.market_open_evidence()["contract_fresh_today"] is False and calls["n"] == 0  # never before 08:00
    monkeypatch.setattr(ShioajiTWBroker, "_now_tw", staticmethod(lambda: datetime.now(TW_TZ).replace(hour=8, minute=30)))
    assert b.market_open_evidence()["contract_fresh_today"] is True and calls["n"] == 1
    b._contract_update_date_seen = ""
    b.market_open_evidence()
    assert calls["n"] == 1  # throttled: at most one probe per 60 s
    b._connected = False
    b._contract_probe_last_mono = -1e9
    b.market_open_evidence()
    assert calls["n"] == 1  # an unhealthy broker never probes


# =============================================================== P1-1 buys vs `exiting`


def test_p1_1_exit_cancels_buys_skips_new_buys_and_late_buy_fill_keeps_exiting(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    _set_session(eng, TUE, 10, 0)
    fake.limits["2330"] = (120.0, 150.0)
    md.set_override("2330", 140.0)
    buy = eng._execute_buy(db.get_bot(bot.id), None, 1000, 125.0, "一鍵加碼（在途）")
    assert buy["event"] == "order_submitted"
    buy_oid = buy["order"]["id"]
    md.set_override("2330", 134.0)  # below the NT$135 stop line -> exiting
    eng.evaluate_all_bots()
    b = db.get_bot(bot.id)
    assert b.tp_tiers[2].status == "exiting" and db.get_order_by_id(buy_oid).status == "cancelled"

    # Resting buys are never (re)placed while exiting
    b.tranches[0].status, b.tranches[0].filled_shares, b.tranches[0].trigger_price = "waiting", 0, 125.0
    db.save_bot(b)
    assert eng._place_tw_resting_buys(db.get_bot(bot.id), get_tw_market_session(_at(TUE, 10, 1))) == []

    # A late buy fill during the exit: trailing / exiting state and the stop line are kept
    b = db.get_bot(bot.id)
    staged, high = b.tp_tiers[2].staged_order_id, b.trailing_high_price
    late = OrderRecord(id="ord-late", broker_order_id="LATE", broker_type="shioaji_tw_live", bot_id=b.id, leg_type="manual_bot",
                       symbol="2330", action="BUY", quantity=200, limit_price=134.0, notional_usd=0.0, fee_usd=0.0,
                       status="filled", cycle_count=b.cycle_count, created_at="2026-12-08T02:00:00+00:00")
    eng._apply_buy_fill(b, None, 200, 134.0, late)
    after = db.get_bot(bot.id)
    t3 = after.tp_tiers[2]
    assert after.trailing_armed and t3.exit_active and t3.status == "exiting"
    assert t3.staged_order_id == staged and after.trailing_high_price == high


def test_p1_1_us_bot_never_buys_while_exiting(tmp_path: Path):
    from backend.tests.test_strategy_engine import make_live_engine

    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(CreateBotRequest(symbol="SMH", budget_usd=10000.0, tranche_weights=[25, 31, 44],
                                          buy_drops_pct=[0, 10, 20], immediate_first_tranche=True))
    o = db.list_open_orders()[0]
    upd = live.order_updates[o.broker_order_id]
    upd.status, upd.filled_qty, upd.avg_fill_price = "filled", o.quantity, 100.0
    eng.sync_broker_orders()
    b = db.get_bot(bot.id)
    b.trailing_armed, b.trailing_high_price = True, 120.0
    b.tp_tiers[0].status = b.tp_tiers[1].status = "filled"
    b.tp_tiers[2].exit_active, b.tp_tiers[2].status = True, "exiting"
    db.save_bot(b)
    n = len(live.placed_orders)
    md.set_override("SMH", 89.0)  # T2 trigger (-10%) while liquidating
    eng.evaluate_all_bots()
    assert not any(r.action == "BUY" for r in live.placed_orders[n:])


# =============================================================== P1-2 / P1-15 corporate actions


def test_p1_2_tpex_schedule_merge_and_kind_parsing():
    twse = [{"Date": "1151210", "Code": "2330", "Name": "台積電", "Exdividend": "息", "CashDividend": "7.0"},
            {"Date": "1151204", "Code": "2345", "Exdividend": "權", "SubscriptionRatio": "0.0178"}]
    tpex = [{"ExRightsExDividendDate": "115/12/07", "SecuritiesCompanyCode": "00679B", "CashDividend": "0.45",
             "StockDividend": "0"},
            {"ExRightsExDividendDate": "1151207", "SecuritiesCompanyCode": "6488", "CashDividend": "3",
             "StockDividend": "0.5"}]
    sch = merge_ex_rights_schedules(parse_ex_rights_schedule(twse), parse_ex_rights_schedule(tpex), None)
    assert sch["2330"] == {"date": "2026-12-10", "kind": "息"} and sch["2345"]["kind"] == "權"
    assert classify_corporate_action("00679B", MON, sch) == "cash_dividend"  # OTC bond ETF pure dividend
    assert classify_corporate_action("6488", MON, sch) == "rights"
    assert merge_ex_rights_schedules(None, None) is None


def test_p1_2_close_recorded_from_1335_and_overwritten_by_newer_close(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    _set_session(eng, MON, 10, 0)
    bot = eng.create_bot(CreateBotRequest(symbol="2330", budget_usd=110_000.0, tranche_weights=[100], buy_drops_pct=[10],
                                          immediate_first_tranche=False))
    fake.quote_ts = _at(MON, 13, 30).isoformat()
    _set_session(eng, MON, 13, 31)
    eng._record_tw_closes([db.get_bot(bot.id)], eng.get_market_session())
    assert db.get_kv("tw_close:2330") is None  # the closing auction may not be final yet
    _set_session(eng, MON, 13, 36)
    eng._record_tw_closes([db.get_bot(bot.id)], eng.get_market_session())
    assert json.loads(db.get_kv("tw_close:2330"))["close"] == 100.0
    md.set_override("2330", 101.0)  # a newer real close the same day overwrites
    eng._record_tw_closes([db.get_bot(bot.id)], eng.get_market_session())
    assert json.loads(db.get_kv("tw_close:2330")) == {"date": MON, "close": 101.0}


def test_p1_2_unknown_reference_change_pauses_buys_only_and_keeps_exit_orders(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    _set_session(eng, TUE, 8, 10)
    b = db.get_bot(bot.id)
    sell = eng._execute_sell(b, b.tp_tiers[2], 1000, 140.0, "保護出場單", fake.get_quote("2330"))
    assert sell["event"] == "order_submitted"
    db.set_kv("tw_close:2330", json.dumps({"date": MON, "close": 100.0}))
    fake.refs["2330"] = 95.0  # not in any ex-right schedule
    eng._ex_rights_fetcher = lambda: {}
    evs = eng._check_tw_corporate_actions([db.get_bot(bot.id)])
    after = db.get_bot(bot.id)
    assert [e["event"] for e in evs] == ["corporate_action_buy_paused"]
    assert after.buy_paused and after.buy_pause_reason == "corporate_action" and not after.is_paused
    assert db.get_order_by_id(sell["order"]["id"]).status == "submitted"  # exit protection untouched
    assert "僅暫停買進" in format_event_telegram_html({**evs[0], "account_id": "shioaji_tw_live"})
    eng.update_bot(bot.id, se_mod.UpdateBotRequest(buy_paused=False))
    assert db.get_bot(bot.id).buy_pause_reason is None


def test_p1_2_reference_above_close_is_a_confirmed_share_change(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    _set_session(eng, TUE, 8, 10)
    bot = eng.create_bot(CreateBotRequest(symbol="2330", budget_usd=110_000.0, tranche_weights=[100], buy_drops_pct=[10],
                                          immediate_first_tranche=False))
    db.set_kv("tw_close:2330", json.dumps({"date": MON, "close": 100.0}))
    fake.refs["2330"] = 200.0  # capital reduction: the reference can only rise with fewer shares
    eng._ex_rights_fetcher = lambda: {}
    evs = eng._check_tw_corporate_actions([db.get_bot(bot.id)])
    after = db.get_bot(bot.id)
    assert evs[0]["event"] == "corporate_action_paused" and after.pause_reason == "corporate_action"
    assert after.corporate_action_note


def test_p1_15_etf_bot_constituents_rights_pause_and_cash_dividend_scales_nav_lines(tmp_path: Path):
    from backend.tests.test_custom_etf_bots import TW3, Rig

    rig = Rig(tmp_path, "shioaji_tw_live", basket=TW3)
    bot = rig.eng.create_bot(rig.req(immediate_first_tranche=False, buy_drops_pct=[5, 10, 20]))
    refs: dict[str, float] = {s: px for s, (px, _w) in TW3.items()}
    rig.eng.broker.get_reference_price = lambda s: refs.get(s)  # type: ignore[attr-defined]
    for s, (px, _w) in TW3.items():
        rig.db.set_kv(f"tw_close:{s}", json.dumps({"date": MON, "close": px}))
    se_mod._utc_now = lambda: _at(TUE, 8, 10)
    refs["2303"] = 50.0 * 0.96  # 2303 pure cash dividend 4%
    rig.eng._ex_rights_fetcher = lambda: {"2303": {"date": TUE, "kind": "息"}}
    before = rig.bot(bot.id)
    evs = rig.eng._check_tw_corporate_actions([before])
    after = rig.bot(bot.id)
    assert [e["event"] for e in evs] == ["ex_dividend_adjusted"]
    ratio = evs[0]["ratio"]
    assert 0.99 < ratio < 1.0  # weight-scaled: 2303's NAV share * 4%
    assert after.tranches[0].trigger_price == pytest.approx(round(before.tranches[0].trigger_price * ratio, 2), abs=0.011)
    assert not after.is_paused and not after.buy_paused

    se_mod._utc_now = lambda: _at(WED, 8, 10)
    for s in TW3:
        rig.db.set_kv(f"tw_close:{s}", json.dumps({"date": TUE, "close": refs[s]}))
    refs["2317"] = refs["2317"] * 0.5  # 2317 stock dividend: share count changes
    rig.eng._ex_rights_fetcher = lambda: {"2317": {"date": WED, "kind": "權"}}
    evs2 = rig.eng._check_tw_corporate_actions([rig.bot(bot.id)])
    paused = rig.bot(bot.id)
    assert evs2[0]["event"] == "corporate_action_paused" and paused.is_paused and paused.pause_reason == "corporate_action"


# =============================================================== P1-3 / P1-4 Shioaji 1.8.0 objects


class _V2Contracts:
    """Shioaji 1.8.0 `api.contracts` (v2 ContractsApi): no `.Stocks`, `get()` -> base, `info(base)` -> StockInfo."""

    def __init__(self, infos: dict[str, Any], fail: bool = False) -> None:
        self.infos, self.fail, self.info_calls = infos, fail, 0

    def get(self, code, region=None, security_type=None, exchange=None):
        return types.SimpleNamespace(code=code, region=region, security_type=security_type)

    def info(self, base):
        self.info_calls += 1
        if self.fail:
            raise RuntimeError("v2 contracts service unavailable")
        return self.infos.get(base.code)


def test_p1_3_disposition_read_from_v2_stockinfo_and_v1_contract_lookup(monkeypatch, caplog):
    b, api, _ = _tw_broker(monkeypatch, settings=LIVE_TW)
    v1 = _FakeContracts(api._contracts_tw, api._contracts_us)  # v1 container now lives at `api.Contracts`
    info = types.SimpleNamespace(code="2330", disposition_level=2, disposition_match_interval_min=20,
                                 disposition_max_lots_single_order=10, disposition_max_lots_total_orders=50,
                                 disposition_prepay_ratio=1.0, reference=1000.0, limit_up=1100.0, limit_down=900.0)
    v2 = _V2Contracts({"2330": info})
    api.contracts, api.Contracts = v2, v1
    b._contract_cache.clear()
    # The v1 `Stock` (with the daily band) is found under `api.Contracts`, not the v2 base object
    assert b._get_tw_contract("2330").limit_up == 1100.0
    d = b.get_disposition_info("2330")
    assert d is not None and d.level == 2 and d.match_interval_min == 20 and d.prepay_ratio == 1.0
    b.get_disposition_info("2330")
    assert v2.info_calls == 1  # cached for the Taipei day
    # Non-numeric placeholder fields (auto-attribute mocks) are never read as a disposition stock
    v2b = _V2Contracts({"2330": types.SimpleNamespace(disposition_level=object(), disposition_prepay_ratio="n/a")})
    api.contracts = v2b
    b._stock_info_cache.clear()
    assert b.get_disposition_info("2330") is None
    # A real v2 failure while connected is logged, never silently swallowed
    api.contracts = _V2Contracts({}, fail=True)
    b._stock_info_cache.clear()
    with caplog.at_level(logging.WARNING):
        assert b.get_disposition_info("2330") is None
    assert any("StockInfo lookup failed" in r.message for r in caplog.records)


def test_p1_4_reserve_stock_real_signature_and_response_parsing(monkeypatch):
    b, api, _ = _tw_broker(monkeypatch, settings=LIVE_TW)
    seen: list[tuple] = []

    def _resp(status=None, info="", error=None, inner=True):
        if not inner:
            return types.SimpleNamespace(error=error, response=None, status=status)
        return types.SimpleNamespace(error=error, response=types.SimpleNamespace(status=status, info=info, share=1000))

    answers = [_resp(True, "預收券成功"), _resp(False, "券源不足"), _resp(None, "", error="AccountNotSign"),
               _resp(status=False, inner=False)]

    def reserve_stock(contract, share, account=None, timeout=30000, cb=None):
        seen.append((contract.code, share, account))
        return answers.pop(0)

    api.reserve_stock = reserve_stock
    assert b.reserve_stock("2330", 1000) == (True, "預收券成功")
    assert seen[0] == ("2330", 1000, b._tw_account)  # (contract, share, account=...) — never account first
    ok2, msg2 = b.reserve_stock("2330", 1000)
    assert ok2 is False and "券源不足" in msg2  # status False is a failure even without an exception
    assert b.reserve_stock("2330", 1000)[0] is False  # `.error` set
    assert b.reserve_stock("2330", 1000)[0] is False  # legacy shape with status False

    legacy: list[tuple] = []
    api.reserve_stock = lambda contract, share: (legacy.append((contract.code, share)), _resp(True, "ok"))[1]
    assert b.reserve_stock("2330", 500)[0] is True and legacy == [("2330", 500)]  # mock without `account=`


# =============================================================== P1-5 manual disposition sells reserve first


def test_p1_5_manual_spot_sell_reserves_and_reserve_failure_keeps_intent(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    _set_session(eng, MON, 10, 0)
    eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=2000, order_type="LMT", limit_price=100.0))
    _fill_all(eng, fake, db, 100.0)
    fake.disp["2330"] = DispositionInfo(level=1, match_interval_min=5, prepay_ratio=1.0)
    _set_session(eng, TUE, 10, 0)
    eng.place_spot_order(SpotOrderRequest(symbol="2330", action="SELL", quantity=1000, order_type="LMT", limit_price=100.0))
    assert fake.reserved == [("2330", 1000)] and fake.placed[-1].action == "SELL"

    fake.reserve_stock = lambda s, q: (False, "券源不足")  # type: ignore[method-assign]
    n = len(fake.placed)
    with pytest.raises(ValueError, match="預收券"):
        eng.place_spot_order(SpotOrderRequest(symbol="2330", action="SELL", quantity=500, order_type="LMT", limit_price=100.0))
    assert len(fake.placed) == n
    db.save_compensation_order(QueuedCompensationOrder(
        id="comp-disp", source="spot", leg_type="spot", symbol="2330", action="SELL", quantity=500,
        original_trigger_price=100.0, min_sell_floor_price=100.0, reason="處置股賣出", target_et_date=TUE,
        created_at="2026-12-07T08:00:00+00:00",
    ))
    eng.process_compensation_queue()
    c = db.get_compensation_order("comp-disp")
    assert c.status == "queued" and c.wait_code == "disposition_reserve_failed" and c.next_retry_at
    assert len(fake.placed) == n


# =============================================================== P1-6 yd_quantity


def test_p1_6_yd_cache_not_before_0800_reverified_when_lower_and_missing_is_unknown(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    calls = {"n": 0}

    def _positions():
        calls["n"] += 1
        return fake.positions

    fake.list_positions = _positions  # type: ignore[method-assign]
    fake.positions = [BrokerPosition(symbol="2330", quantity=2000, yd_quantity=0)]
    _set_session(eng, TUE, 7, 30)
    assert eng._tw_yd_map() is None and calls["n"] == 0  # yesterday's books are never cached overnight
    _set_session(eng, TUE, 8, 5)
    clock = {"t": 1000.0}
    eng._mono = lambda: clock["t"]  # type: ignore[method-assign]
    assert eng._t1_cap(2000, "2330") == 0 and calls["n"] == 2  # a lower cap is re-verified once right away
    fake.positions = [BrokerPosition(symbol="2330", quantity=2000, yd_quantity=2000)]  # broker rolled its books
    clock["t"] = 1030.0
    assert eng._t1_cap(2000, "2330") == 0 and calls["n"] == 2  # 60 s throttle
    clock["t"] = 1061.0
    assert eng._t1_cap(2000, "2330") == 2000 and calls["n"] == 3  # re-verified: the stale cache never locks exits
    fake.positions = [BrokerPosition(symbol="2330", quantity=2000, yd_quantity=None), BrokerPosition(symbol="2317", quantity=1, yd_quantity=1)]
    eng._tw_yd_cache = {"date": "", "map": None, "mono": -1e9, "refetch_mono": -1e9}
    assert eng._tw_broker_sell_cap("2330") is None and eng._tw_broker_sell_cap("2454") is None  # unknown != 0


def test_p1_6_shioaji_simulation_and_unit_share_lots_bug_guard(monkeypatch, caplog):
    sim, sim_api, _ = _tw_broker(monkeypatch, settings=SIM_TW)
    sim_api.positions_tw = [types.SimpleNamespace(code="2330", quantity=3000, price=100.0, last_price=100.0, yd_quantity=3000)]
    assert sim.list_positions()[0].yd_quantity is None  # the sim server has no real "held since yesterday"

    b, api, _ = _tw_broker(monkeypatch, settings=LIVE_TW)
    common_calls = {"n": 0}

    def _list_positions(account=None, unit=None):
        if unit == "Common":
            common_calls["n"] += 1
            return [types.SimpleNamespace(code="2330", quantity=5, price=100.0, last_price=100.0, yd_quantity=3)]
        return [types.SimpleNamespace(code="2330", quantity=5000, price=100.0, last_price=100.0, yd_quantity=3)]

    api.list_positions = _list_positions
    with caplog.at_level(logging.WARNING):
        pos = b.list_positions()
    assert pos[0].quantity == 5000 and pos[0].yd_quantity is None  # never a 3-share sell cap on 3,000 real shares
    assert any("LOTS" in r.message for r in caplog.records)
    b.list_positions()
    assert common_calls["n"] == 1  # one cross-check per login / day

    b2, api2, _ = _tw_broker(monkeypatch, settings=LIVE_TW)
    api2.list_positions = lambda account=None, unit=None: (
        [types.SimpleNamespace(code="2330", quantity=5, price=100.0, last_price=100.0, yd_quantity=0)]
        if unit == "Common"
        else [types.SimpleNamespace(code="2330", quantity=5000, price=100.0, last_price=100.0, yd_quantity=3)]
    )
    assert b2.list_positions()[0].yd_quantity == 3  # yd scales with the unit -> genuinely 3 shares


# =============================================================== P1-7 "429" text never means "not sent"


def test_p1_7_429_substring_is_ambiguous_only_exact_classes_or_status_code(monkeypatch):
    class RateLimitError(Exception):
        pass

    class HttpErr(Exception):
        def __init__(self, msg: str, status_code: int) -> None:
            super().__init__(msg)
            self.status_code = status_code

    assert classify_place_order_exception(None, TimeoutError("order 4291 timeout after 429 ms")) == "ambiguous"
    assert classify_place_order_exception(None, RuntimeError("HTTP 429 Too Many Requests")) == "ambiguous"
    assert classify_place_order_exception(None, RateLimitError("slow down")) == "rate_limited"
    assert classify_place_order_exception(None, HttpErr("x", 429)) == "rate_limited"
    assert classify_place_order_exception(None, HttpErr("x", 500)) == "ambiguous"

    from backend.brokers.base import BrokerOrderRequest

    b, api, _ = _tw_broker(monkeypatch, settings=LIVE_TW)

    def _boom(contract, order):
        raise TimeoutError("request 4290 timed out (429)")

    api.place_order = _boom
    res = b.place_order(BrokerOrderRequest(symbol="2330", action="BUY", quantity=1000, limit_price=1000.0, order_type="LMT", tif="ROD"))
    assert res.status == "unknown"  # locked for reconciliation, never re-sent


# =============================================================== P1-8 whole + odd legs roll into one row


def test_p1_8_two_expired_legs_roll_into_one_next_day_row(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    cid = _queue_spot(eng, action="BUY", quantity=1500, order_type="LMT", limit_price=95.0)
    _set_session(eng, MON, 8, 35)
    eng.process_compensation_queue()
    legs = sorted((o for o in db.list_open_orders() if o.comp_id == cid), key=lambda o: -o.quantity)
    assert [o.quantity for o in legs] == [1000, 500]
    _set_session(eng, MON, 13, 40)
    eng.sync_broker_orders()  # both legs expire unfilled at the close
    rolled = db.get_compensation_order(f"{cid}-d1")
    assert rolled is not None and rolled.status == "queued" and rolled.quantity == 1500
    assert sorted(rolled.rolled_order_ids) == sorted(o.id for o in legs)
    for o in legs:  # replaying an expiry never double-counts
        assert eng._on_order_session_expired(db.get_order_by_id(o.id)) is None
    assert db.get_compensation_order(f"{cid}-d1").quantity == 1500


# =============================================================== P1-9 08:30 manual limits / market


def test_p1_9_preopen_uses_user_limit_and_market_intent_waits_for_0900(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    cb = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=105.0)
    _set_session(eng, MON, 10, 0)
    eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1000, order_type="LMT", limit_price=100.0))
    _fill_all(eng, fake, db, 100.0)
    cs = _queue_spot(eng, action="SELL", quantity=1000, order_type="LMT", limit_price=96.0)
    cm = _queue_spot(eng, action="BUY", quantity=1000, order_type="MKT")
    _set_session(eng, TUE, 8, 35)
    fake.stale_quotes = True
    n = len(fake.placed)
    eng.process_compensation_queue()
    got = sorted((r.action, r.limit_price) for r in fake.placed[n:])
    assert got == [("BUY", 105.0), ("SELL", 96.0)]  # the user's own limits, never reference ± slippage
    assert db.get_compensation_order(cb).status == "executed" and db.get_compensation_order(cs).status == "executed"
    mkt = db.get_compensation_order(cm)
    assert mkt.status == "queued" and mkt.wait_code == "preopen_wait"
    fake.stale_quotes = False
    _set_session(eng, TUE, 9, 1)
    eng.process_compensation_queue()
    assert db.get_compensation_order(cm).status == "executed" and fake.placed[-1].action == "BUY"


# =============================================================== P1-10 temporary broker rejections


def test_p1_10_temporary_reject_requeues_unexplained_reject_fails(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    cid = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=99.0)
    _set_session(eng, MON, 9, 5)
    fake.reject_next = ["非交易時間，委託失敗"]
    eng.process_compensation_queue()
    item = db.get_compensation_order(cid)
    assert item.status == "queued" and item.next_retry_at and "暫時拒單" in item.resolution_note
    rej = [o for o in db.list_orders() if o.status == "rejected"]
    assert rej and all(o.comp_id is None for o in rej)  # detached: the retry is not a "duplicate"
    item.next_retry_at = None
    db.save_compensation_order(item)
    eng.process_compensation_queue()
    assert db.get_compensation_order(cid).status == "executed"

    cid2 = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=98.0)
    _set_session(eng, MON, 9, 6)
    fake.reject_next = ["INVALID PARAMETER #77"]
    eng.process_compensation_queue()
    assert db.get_compensation_order(cid2).status == "failed"


# =============================================================== P1-11 user cancel after the close


def test_p1_11_user_cancel_after_close_never_rolls_the_intent(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    cid = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=95.0)
    _set_session(eng, MON, 8, 35)
    eng.process_compensation_queue()
    o = next(x for x in db.list_open_orders() if x.comp_id == cid)
    _set_session(eng, MON, 13, 40)
    res = eng.cancel_order_by_id(o.id)
    after = db.get_order_by_id(o.id)
    assert after.status in ("expired", "cancelled") and after.user_cancel_requested and res["ok"]
    assert db.get_compensation_order(f"{cid}-d1") is None


# =============================================================== P1-12 ~ P1-14 Custom ETF bots


def test_p1_12_partially_sent_leg_deferred_by_cash_never_rebuys_sent_shares(tmp_path: Path):
    from backend.tests.test_custom_etf_bots import Rig

    rig = Rig(tmp_path, "shioaji_tw_live", basket={"2303": (50.0, 90.0), "2317": (200.0, 10.0)})
    rig.at("after_hours", FRI)
    bot = rig.eng.create_bot(rig.req())
    comp = next(c for c in rig.db.list_compensation_orders(status="queued") if c.symbol == "2303")
    planned = comp.quantity
    assert planned > 1000 and planned % 1000
    real_submit = rig.eng._submit_order
    calls = {"n": 0}

    def _submit(req, *a, **k):
        calls["n"] += int(req.symbol == "2303")
        if req.symbol == "2303" and calls["n"] == 2:
            raise se_mod._InsufficientFundsBlockedOrder("交割款暫不足", block_code="insufficient_cash")
        return real_submit(req, *a, **k)

    rig.eng._submit_order = _submit  # type: ignore[method-assign]
    rig.at("rth", comp.target_et_date)
    rig.tick()
    c = rig.db.get_compensation_order(comp.id)
    sent = sum(o.quantity for o in rig.db.list_open_orders() if o.symbol == "2303")
    assert c.status == "queued" and c.is_gap_fill and c.quantity == planned - sent
    rig.eng._submit_order = real_submit  # type: ignore[method-assign]
    for _ in range(3):
        rig.due_now()
        rig.tick()
        rig.fill_open()
    assert rig.shares(bot.id)["2303"] == planned  # exactly the plan, the sent part never bought twice


def test_p1_13_locked_limit_down_constituent_still_gets_its_stop_refill(tmp_path: Path):
    from backend.brokers.base import QuoteLiveness
    from backend.tests.test_custom_etf_bots import Rig

    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    for k in (1.25, 1.35):
        rig.scale(k)
        rig.tick()
        rig.fill_open()
    assert rig.bot(bot.id).trailing_armed
    rig.scale(1.2)
    rig.tick()
    stop_amd = next(o for o in rig.db.list_open_orders() if o.symbol == "AMD")
    cancelled = rig.live.order_updates[stop_amd.broker_order_id]  # e.g. expired: refill needed
    cancelled.status, cancelled.cancel_quantity = "cancelled", cancelled.order_qty - cancelled.filled_qty
    rig.eng.sync_broker_orders()
    real = rig.live.get_quote
    rig.live.get_quote = lambda s: real(s).model_copy(update={"rth_session_ready": s != "AMD"})  # AMD locked, no open
    rig.live.quote_liveness = lambda s: QuoteLiveness(stream_alive=True, stream_age_sec=1.0, symbol_session_today=True)
    n = len(rig.sent)
    for _ in range(3):
        rig.due_now()
        rig.tick()
    assert any(r.symbol == "AMD" and r.action == "SELL" for r in rig.sent[n:])


def test_p1_14_halted_tp1_leg_never_freezes_tp2_or_trailing(tmp_path: Path):
    from backend.tests.test_custom_etf_bots import Rig

    rig = Rig(tmp_path, "shioaji_live")
    bot = rig.eng.create_bot(rig.req())
    rig.fill_open()
    real = rig.live.get_quote
    rig.live.get_quote = lambda s: real(s).model_copy(update={"is_halted": s == "AMD"})
    rig.scale(1.25)  # TP1 (+20%)
    rig.tick()
    rig.fill_open()  # healthy TP1 legs fill, AMD's stays open (halted)
    assert rig.bot(bot.id).tp_tiers[0].status != "filled"
    n = len(rig.sent)
    rig.scale(1.35)  # TP2 (+30%)
    rig.tick()
    assert {r.symbol for r in rig.sent[n:] if r.action == "SELL"} == {"NVDA", "AVGO"}
    rig.fill_open()
    rig.tick()
    assert rig.bot(bot.id).trailing_armed  # the trailing stop arms past the halted leg


# =============================================================== P1-16 / P1-17


def test_p1_16_preview_counts_t0_shares_as_deferred_not_insufficient(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    _set_session(eng, MON, 10, 0)
    eng.place_spot_order(SpotOrderRequest(symbol="2330", action="BUY", quantity=1300, order_type="LMT", limit_price=100.0))
    _fill_all(eng, fake, db, 100.0)
    pv = eng.preview_spot_order(SpotOrderRequest(symbol="2330", action="SELL", quantity=1300, order_type="LMT", limit_price=101.0))
    assert pv["sufficient_shares"] is True and pv["sufficient_shares_now"] is False and pv["t1_deferred_quantity"] == 1300
    res = eng.place_spot_order(SpotOrderRequest(symbol="2330", action="SELL", quantity=1300, order_type="LMT", limit_price=101.0))
    assert res["queued"] is True and res["wait_code"] == "t1_locked"


def test_p1_17_active_intents_never_truncated_from_dashboard(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    db.save_compensation_order(QueuedCompensationOrder(
        id="comp-oldest-live", source="spot", leg_type="spot", symbol="2330", action="BUY", quantity=1000,
        original_trigger_price=100.0, reason="最舊仍排隊", created_at="2026-01-01T00:00:00+00:00",
    ))
    for i in range(130):
        db.save_compensation_order(QueuedCompensationOrder(
            id=f"comp-done-{i}", source="spot", leg_type="spot", symbol="2330", action="BUY", quantity=1,
            original_trigger_price=100.0, reason="x", status="executed", created_at=f"2026-11-{(i % 28) + 1:02d}T00:00:00+00:00",
        ))
    rows = db.list_compensation_orders()
    assert "comp-oldest-live" in {c.id for c in rows} and len(rows) == 101
    snap = eng.get_dashboard_snapshot()
    assert any(c["id"] == "comp-oldest-live" for c in snap["compensation_queue"])


# =============================================================== P2-1 / P2-5 / P2-7 / P2-12


def test_p2_1_closure_cancels_todays_orders_and_requeues_manual_intent_once(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    cid = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=95.0)
    _set_session(eng, MON, 8, 35)
    eng.process_compensation_queue()
    o = next(x for x in db.list_open_orders() if x.comp_id == cid)
    se_mod._utc_now = lambda: _at(MON, 9, 6)
    evs = eng._register_tw_market_closure(MON_D, "測試")
    assert evs[0]["event"] == "market_closure_observed" and evs[0]["cancelled_orders"] == 1
    after = db.get_order_by_id(o.id)
    assert after.status == "cancelled" and after.closure_cancel_date == MON and after.intent_closure_rolled
    roll = db.get_compensation_order(after.intent_closure_rolled)
    assert roll.status == "queued" and roll.target_et_date == TUE and roll.quantity == 1000 and roll.max_buy_limit_price == 95.0
    assert roll.intent_days_used == 0  # a closure is not a real trading day
    assert eng._on_order_session_expired(after) is None  # never rolled twice


def test_p2_5_filled_odd_leg_repoints_staged_order_to_live_sibling(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    _set_session(eng, TUE, 10, 0)
    b = db.get_bot(bot.id)
    b.trailing_armed = False
    held = b.total_shares
    assert held > 1000 and held % 1000
    b.tp_tiers[0].status, b.tp_tiers[0].planned_shares, b.tp_tiers[0].target_price = "waiting", held, 120.0
    db.save_bot(b)
    eng._execute_sell_all_legs(db.get_bot(bot.id), db.get_bot(bot.id).tp_tiers[0], held, 120.0, "TP1 整零", None)
    odd = next(o for o in db.list_open_orders() if o.quantity < 1000)
    whole = next(o for o in db.list_open_orders() if o.quantity == 1000)
    upd = fake.updates[odd.broker_order_id]
    upd.status, upd.filled_qty, upd.avg_fill_price = "filled", odd.quantity, 120.0
    eng.sync_broker_orders()
    t1 = db.get_bot(bot.id).tp_tiers[0]
    assert t1.staged_order_id in (whole.id, whole.broker_order_id)
    assert eng._get_reserved_bot_sell_shares(bot.id) == 1000  # never 1000 + the tier remainder again


def test_p2_7_rebound_never_re_hits_cancel_api_while_cancel_pending(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    _set_session(eng, TUE, 10, 0)
    fake.limits["2330"] = (120.0, 150.0)
    md.set_override("2330", 134.0)
    eng.evaluate_all_bots()
    for o in db.list_open_orders():
        o.status = "cancel_pending"
        o.next_cancel_retry_at = (datetime.now(timezone.utc) + timedelta(minutes=5)).isoformat()
        db.save_order(o)
    fake.cancel_calls.clear()
    md.set_override("2330", 140.0)
    eng.evaluate_all_bots()
    eng.evaluate_all_bots()
    assert fake.cancel_calls == []


def test_p2_12_preopen_carryover_waits_when_reference_back_above_stop_line(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    b = db.get_bot(bot.id)
    b.tp_tiers[2].exit_active, b.tp_tiers[2].status = True, "exiting"
    db.save_bot(b)
    _set_session(eng, WED, 8, 35)
    fake.limits["2330"] = (126.0, 154.0)
    fake.refs["2330"] = 140.0  # previous close already above the NT$135 stop line
    n = len(fake.placed)
    eng._tw_preopen_exit_carryover(db.get_bot(bot.id), eng.get_market_session())
    assert len(fake.placed) == n
    fake.refs["2330"] = 130.0  # still below: queue at today's limit-down
    eng._tw_preopen_exit_carryover(db.get_bot(bot.id), eng.get_market_session())
    assert fake.placed[n:] and all(r.limit_price == 126.0 for r in fake.placed[n:])


def test_new_events_render_with_account_currency():
    for kind in ("market_closure_recovered", "corporate_action_buy_paused", "compensation_waiting_retry"):
        txt = format_event_telegram_html({"event": kind, "account_id": "shioaji_tw_live", "reason": "NT$100.00 測試", "item": {"symbol": "2330"}})
        assert txt and "NT$" in txt and "$100" not in txt.replace("NT$100", "")
    _ = (BrokerAccountBalance, BrokerType, AccountManager, MarketDataProvider)


# =============================================================== Final red-team round: P1-A / P1-B / P2-3..P2-7


def test_p1_a_tpex_exright_prepost_official_endpoint_and_double_r_keys(monkeypatch):
    from backend.engine import corporate_actions as ca

    assert ca.TPEX_EXRIGHT_URLS == ("https://www.tpex.org.tw/openapi/v1/tpex_exright_prepost",)
    payload = [  # shape of the official `tpex_exright_prepost` JSON (note the official "ExRrights" spelling)
        {"ExRrightsExDividendDate": "1151126", "SecuritiesCompanyCode": "00679B", "CompanyName": "元大美債20年",
         "ExRrightsExDividend": "除息", "CashDividend": "0.4500", "StockDividendRatio": "0"},
        {"ExRrightsExDividendDate": "1151127", "SecuritiesCompanyCode": "6488", "CompanyName": "環球晶",
         "ExRrightsExDividend": "除權息", "CashDividend": "3.00", "StockDividendRatio": "0.05"},
        {"ExRrightsExDividendDate": "1151128", "SecuritiesCompanyCode": "3105", "CompanyName": "穩懋",
         "ExRrightsExDividend": "", "CashDividend": "0", "StockDividendRatio": "0.10"},
    ]
    sch = ca.parse_ex_rights_schedule(payload)
    assert sch["00679B"] == {"date": "2026-11-26", "kind": "息"}
    assert sch["6488"] == {"date": "2026-11-27", "kind": "權息"}
    assert sch["3105"] == {"date": "2026-11-28", "kind": "權"}  # inferred from StockDividendRatio
    assert ca.classify_corporate_action("00679B", "2026-11-26", sch) == "cash_dividend"

    seen: list[str] = []

    class _Resp:
        status_code = 200

        def json(self):
            return payload

    import httpx

    monkeypatch.setattr(httpx, "get", lambda url, **kw: (seen.append(url), _Resp())[1])
    got = ca.fetch_tpex_exright_preannounce(timeout_sec=0.1)
    assert seen == ["https://www.tpex.org.tw/openapi/v1/tpex_exright_prepost"] and got["6488"]["kind"] == "權息"


def test_p1_b_split_manual_comp_first_leg_temporarily_rejected_then_both_legs_sent(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    cid = _queue_spot(eng, action="BUY", quantity=1500, order_type="LMT", limit_price=99.0)
    _set_session(eng, MON, 9, 5)
    fake.reject_next = ["系統維護中，請稍後再試"]
    eng.process_compensation_queue()
    item = db.get_compensation_order(cid)
    assert item.status == "queued" and item.next_retry_at
    rej = [o for o in db.list_orders() if o.status == "rejected"]
    assert rej and all(o.idempotency_key.startswith("rej1:") and not o.comp_id for o in rej)
    item.next_retry_at = None
    db.save_compensation_order(item)
    eng.process_compensation_queue()
    sent = sorted((o.quantity for o in db.list_open_orders() if o.comp_id == cid), reverse=True)
    assert sent == [1000, 500] and db.get_compensation_order(cid).status == "executed"


def test_p2_3_failed_ex_rights_fetch_is_retried_after_10_minutes(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    calls = {"n": 0}

    def _fetch():
        calls["n"] += 1
        return None if calls["n"] == 1 else {"2330": {"date": TUE, "kind": "息"}}

    eng._ex_rights_fetcher = _fetch
    clock = {"t": 5000.0}
    eng._mono = lambda: clock["t"]  # type: ignore[method-assign]
    assert eng._ex_rights_schedule(TUE) is None and calls["n"] == 1
    clock["t"] += 300
    assert eng._ex_rights_schedule(TUE) is None and calls["n"] == 1  # short throttle only
    clock["t"] += 301
    assert eng._ex_rights_schedule(TUE)["2330"]["kind"] == "息" and calls["n"] == 2
    clock["t"] += 10_000
    eng._ex_rights_schedule(TUE)
    assert calls["n"] == 2  # a successful fetch is kept for the day


def test_p2_4_stockinfo_not_pinned_before_0800_and_empty_result_cached_60s(monkeypatch):
    b, api, _ = _tw_broker(monkeypatch, settings=LIVE_TW)
    info = types.SimpleNamespace(code="2330", disposition_level=1, disposition_prepay_ratio=1.0)
    v2 = _V2Contracts({"2330": info})
    api.contracts, api.Contracts = v2, _FakeContracts(api._contracts_tw, api._contracts_us)
    monkeypatch.setattr(ShioajiTWBroker, "_now_tw", staticmethod(lambda: datetime.now(TW_TZ).replace(hour=7, minute=40)))
    b.get_disposition_info("2330")
    b.get_disposition_info("2330")
    assert v2.info_calls == 2  # before 08:00 nothing is pinned for the day
    monkeypatch.setattr(ShioajiTWBroker, "_now_tw", staticmethod(lambda: datetime.now(TW_TZ).replace(hour=8, minute=40)))
    b.get_disposition_info("2330")
    b.get_disposition_info("2330")
    assert v2.info_calls == 3
    v2_none = _V2Contracts({})
    api.contracts = v2_none
    b._stock_info_cache.clear()
    assert b.get_disposition_info("2330") is None
    b.get_disposition_info("2330")
    assert v2_none.info_calls == 1  # empty answer cached briefly...
    code_hit = b._stock_info_cache["2330"]
    b._stock_info_cache["2330"] = (code_hit[0], None, code_hit[2] - 61.0)
    b.get_disposition_info("2330")
    assert v2_none.info_calls == 2  # ...and re-checked after 60 s, never for the whole day


def test_p2_5_chase_branch_never_re_hits_cancel_api_while_cancel_pending(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    bot = _armed_tw_bot(eng, db, fake, md, shares_day=MON)
    _set_session(eng, TUE, 10, 0)
    fake.limits["2330"] = (100.0, 150.0)
    md.set_override("2330", 134.0)
    eng.evaluate_all_bots()
    assert db.get_bot(bot.id).tp_tiers[2].status == "exiting"
    for o in db.list_open_orders():
        o.status = "cancel_pending"
        o.next_cancel_retry_at = (datetime.now(timezone.utc) + timedelta(minutes=5)).isoformat()
        db.save_order(o)
    b = db.get_bot(bot.id)
    b.tp_tiers[2].reprice_cooldown_until = None
    db.save_bot(b)
    fake.cancel_calls.clear()
    md.set_override("2330", 120.0)  # new low below the exit limit: the chase branch
    eng.evaluate_all_bots()
    eng.evaluate_all_bots()
    assert fake.cancel_calls == []


def test_p2_6_pure_odd_lot_yd_zero_truncation_never_locks_protective_exit(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    fake.positions = [BrokerPosition(symbol="2330", quantity=500, yd_quantity=0)]
    _set_session(eng, TUE, 9, 5)
    assert eng._t1_cap(500, "2330") == 500  # local books say free and nothing bought today
    eng._t0_locked = lambda **_k: 200  # type: ignore[method-assign]
    eng._tw_yd_cache = {"date": "", "map": None, "mono": -1e9, "refetch_mono": -1e9}
    assert eng._t1_cap(500, "2330") == 0  # a real buy today: yd = 0 may be genuine -> conservative cap kept
    fake.positions = [BrokerPosition(symbol="2330", quantity=1500, yd_quantity=0)]
    eng._t0_locked = lambda **_k: 0  # type: ignore[method-assign]
    eng._tw_yd_cache = {"date": "", "map": None, "mono": -1e9, "refetch_mono": -1e9}
    assert eng._t1_cap(1500, "2330") == 0  # not a pure odd lot: the guard does not apply


def test_p2_7_pre_submit_requeue_pushes_a_throttled_notification(tmp_path: Path):
    eng, db, md, fake = _live_rig(tmp_path)
    pushed: list[dict] = []
    eng.on_notify_events = pushed.extend
    cid = _queue_spot(eng, action="BUY", quantity=1000, order_type="LMT", limit_price=99.0)
    _set_session(eng, MON, 9, 5)

    def _blocked(*_a, **_k):
        raise ValueError("手動可賣股數不足")

    eng.preview_spot_order = _blocked  # type: ignore[method-assign]
    for _ in range(3):
        item = db.get_compensation_order(cid)
        item.next_retry_at = None
        db.save_compensation_order(item)
        eng.process_compensation_queue()
    waits = [e for e in pushed if e.get("event") == "compensation_waiting_retry"]
    assert len(waits) == 1 and db.get_compensation_order(cid).status == "queued"
    assert "排隊意圖保留" in format_event_telegram_html({**waits[0], "account_id": "shioaji_tw_live"})
