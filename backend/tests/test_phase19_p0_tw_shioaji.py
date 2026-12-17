"""Phase 19 / Wave 1 (P0): Shioaji 1.8.0 pitfalls, TW odd-lot book, session close-out, rejection classes,
stream heartbeat exits, closing auction, typhoon (unscheduled closure) detection."""

from __future__ import annotations

import types
from datetime import date, datetime, timedelta, timezone
from decimal import Decimal
from pathlib import Path
from unittest.mock import MagicMock

import pytest

import backend.engine.strategy_engine as se_mod
from backend.brokers.base import (
    ORDER_DETAIL_INACTIVE_PENDING,
    BrokerOrderRequest,
    BrokerOrderUpdate,
    OddLotQuote,
    QuoteLiveness,
)
from backend.brokers.shioaji_common import balance_fetch_ok, inspect_cancel_response, map_shioaji_status
from backend.brokers.shioaji_tw import ShioajiTWBroker
from backend.brokers.shioaji_us import ShioajiUSBroker
from backend.brokers.paper import MarketDataProvider
from backend.engine.account_manager import AccountManager
from backend.engine.market_hours import (
    TW_TZ,
    clear_dynamic_twse_calendar,
    decide_tw_market_open_state,
    fetch_twse_holiday_schedule,
    get_tw_market_session,
    get_twse_holidays,
    is_sinopac_maintenance_window,
    is_twse_settlement_day,
    is_twse_trading_day,
    parse_twse_holiday_schedule,
    set_dynamic_twse_calendar,
    tw_equity_fill_settlement_date,
    twse_calendar_source,
    unregister_observed_twse_closure,
)
from backend.engine.odd_lot_pricing import odd_lot_limit_price
from backend.engine.reject_classifier import classify_rejection, is_counting_rejection
from backend.models import AppSettings, CreateBotRequest, QueuedCompensationOrder
from backend.notifier import format_event_telegram_html
from backend.tests.test_custom_etf import _frozen_session
from backend.tests.test_strategy_engine import make_live_engine
from backend.tests.test_taiwan_stock_and_subscriptions import _build_fake_shioaji_sdk, _FakeShioajiAPI

LIVE_TW = AppSettings(
    broker_type="shioaji_tw_live", shioaji_simulation=False, shioaji_api_key="K", shioaji_secret_key="S",
    shioaji_ca_path="/tmp/x.pfx", shioaji_ca_password="pw", shioaji_person_id="A123456789",
)
SIM_TW = AppSettings(broker_type="shioaji_tw_sim", shioaji_simulation=True, shioaji_api_key="K", shioaji_secret_key="S")


def _tw_broker(monkeypatch, settings=SIM_TW, api=None, sj=None):
    sj = sj or _build_fake_shioaji_sdk()
    api = api or _FakeShioajiAPI(signed=True)
    api.stock_account.broker_id = "test-branch"
    api.ensure_tw_contract("2330", ref=1000.0, limit_up=1100.0, limit_down=900.0)
    api.ensure_tw_contract("00878", ref=22.8, limit_up=25.05, limit_down=20.55)
    sj.Shioaji = lambda simulation=True: api
    monkeypatch.setattr(ShioajiTWBroker, "_import_shioaji", staticmethod(lambda: sj))
    b = ShioajiTWBroker(settings, MarketDataProvider(enable_live_yahoo=False, market="TW"))
    assert b.connect().connected is True
    return b, api, sj


def _trade(oid: str, status: str, *, acct: str = "", qty: int = 1, deal: int = 0, lot: str = "Common", code: str = "2330"):
    return types.SimpleNamespace(
        order=types.SimpleNamespace(id=oid, action="Buy", quantity=qty, price=100.0, order_lot=lot,
                                    account=types.SimpleNamespace(account_id=acct)),
        status=types.SimpleNamespace(id=oid, status=status, deal_quantity=deal, deals=[]),
        contract=types.SimpleNamespace(code=code),
    )


def _live_bot_with_shares(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(CreateBotRequest(symbol="SMH", budget_usd=10000.0, tranche_weights=[25, 31, 44],
                                          buy_drops_pct=[0, 10, 20], immediate_first_tranche=True))
    o = db.list_open_orders()[0]
    upd = live.order_updates[o.broker_order_id]
    upd.status, upd.filled_qty, upd.avg_fill_price = "filled", o.quantity, 100.0
    eng.sync_broker_orders()
    assert db.get_bot(bot.id).total_shares == o.quantity
    return db, md, live, eng, bot


# ---------------- P0-1 Inactive -> unknown ----------------

def test_p0_1_inactive_maps_to_unknown_never_cancelled(monkeypatch, tmp_path: Path):
    for raw in ("Inactive", "Status.Inactive"):
        assert map_shioaji_status(raw, 0, 1) == "unknown"
        assert ShioajiTWBroker._map_status(raw, 0, 1) == "unknown"
        assert ShioajiUSBroker._map_status(raw, 0, 1) == "unknown"
    assert map_shioaji_status("Cancelled", 0, 1) == "cancelled"
    assert map_shioaji_status("PendingSubmit", 0, 1) == "unknown"
    assert map_shioaji_status("PreSubmitted", 0, 1) == "submitted"

    b, api, _ = _tw_broker(monkeypatch)
    upd = b._parse_trade_to_update(_trade("TW-9", "Inactive", lot="Common", qty=1))
    assert upd is not None and upd.status == "unknown" and upd.status_detail == ORDER_DETAIL_INACTIVE_PENDING

    # Engine: Inactive keeps the order reserved & leg locked (NOT cancelled, NOT needs_review)
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(CreateBotRequest(symbol="SMH", budget_usd=10000.0, tranche_weights=[25, 31, 44],
                                          buy_drops_pct=[0, 10, 20], immediate_first_tranche=True))
    o = db.list_open_orders()[0]
    live.order_updates[o.broker_order_id].status = "unknown"
    live.order_updates[o.broker_order_id].status_detail = ORDER_DETAIL_INACTIVE_PENDING
    evs = eng.sync_broker_orders()
    assert not any(e.get("event") in ("order_needs_review", "order_cancelled") for e in evs)
    assert db.get_order_by_id(o.id).status == "submitted"
    assert db.get_bot(bot.id).tranches[0].status == "submitted"


# ---------------- P0-2 FetchStatus ----------------

def test_p0_2_unfetched_balance_never_treated_as_zero(monkeypatch):
    assert balance_fetch_ok(types.SimpleNamespace(status="Fetched")) == (True, "Fetched")
    assert balance_fetch_ok(types.SimpleNamespace(status=types.SimpleNamespace(value="Fetching")))[0] is False
    assert balance_fetch_ok(types.SimpleNamespace(acc_balance=1))[0] is True  # legacy object w/o status

    b = ShioajiTWBroker(LIVE_TW, MarketDataProvider(enable_live_yahoo=False))
    b._connected = True
    b._tw_account = types.SimpleNamespace(account_type="S", broker_id="test", account_id="mock", signed=True)
    settle = lambda acct: []  # noqa: E731
    b._api = types.SimpleNamespace(account_balance=lambda a: types.SimpleNamespace(acc_balance=0, status="Unfetch", errmsg=""), settlements=settle)
    assert b.get_account_balance() is None
    b._api = types.SimpleNamespace(account_balance=lambda a: types.SimpleNamespace(acc_balance=0, status=types.SimpleNamespace(value="Fetching"), errmsg=""), settlements=settle)
    assert b.get_account_balance() is None
    b._api = types.SimpleNamespace(account_balance=lambda a: types.SimpleNamespace(acc_balance=500000, status="Fetched", errmsg=""), settlements=settle)
    bal = b.get_account_balance()
    assert bal is not None and bal.available_cash_usd == 500000.0

    us = ShioajiUSBroker(AppSettings(broker_type="shioaji_live", shioaji_simulation=False), MarketDataProvider(enable_live_yahoo=False))
    us._connected = True
    us._us_account = types.SimpleNamespace(account_type="H", broker_id="test", account_id="mock", signed=True)
    us._api = types.SimpleNamespace(
        account_balance=lambda a, currency=None: types.SimpleNamespace(currency="USD", balance=Decimal("0"), buying_power=Decimal("0"), status="Unfetch"),
        settlements=settle,
    )
    assert us.get_account_balance() is None


# ---------------- P0-3 named exceptions ----------------

def test_p0_3_system_maintenance_ca_expired_and_outcome_unknown(monkeypatch):
    class SystemMaintenance(Exception):
        pass

    class CaError(Exception):
        pass

    class CaExpiredError(CaError):
        pass

    class OrderOutcomeUnknownError(Exception):
        pass

    req = BrokerOrderRequest(symbol="2330", action="BUY", quantity=1000, limit_price=1000.0, order_type="LMT", tif="ROD")
    for exc_cls, want_status, want_code in (
        (SystemMaintenance, "rejected", "system_maintenance"),
        (CaExpiredError, "rejected", "ca_expired"),
        (OrderOutcomeUnknownError, "unknown", "outcome_unknown"),
    ):
        sj = _build_fake_shioaji_sdk()
        sj.SystemMaintenance, sj.CaError, sj.CaExpiredError, sj.OrderOutcomeUnknownError = (
            SystemMaintenance, CaError, CaExpiredError, OrderOutcomeUnknownError)
        b, api, _ = _tw_broker(monkeypatch, sj=sj)
        calls = {"n": 0}

        def _raise(contract, order, _c=exc_cls):
            calls["n"] += 1
            raise _c("boom")

        api.place_order = _raise
        res = b.place_order(req)
        assert (res.status, res.error_code) == (want_status, want_code)
        if want_code in ("system_maintenance", "ca_expired"):
            # definitely unsent: next attempt short-circuits without hitting the API
            res2 = b.place_order(req)
            assert res2.status == "rejected" and res2.error_code == want_code and calls["n"] == 1
    assert classify_rejection("", "system_maintenance") == "system_maintenance"
    assert classify_rejection("", "ca_expired") == "ca_expired"


# ---------------- P0-4 CA expiry & maintenance window ----------------

def test_p0_4_ca_expiry_warning_and_silent_maintenance(monkeypatch, tmp_path: Path):
    api = _FakeShioajiAPI(signed=True)
    seen: list[str] = []
    api.get_ca_expiretime = lambda pid: (seen.append(pid), datetime.now(TW_TZ).replace(tzinfo=None) + timedelta(days=10, hours=1))[1]
    b, _, _ = _tw_broker(monkeypatch, settings=LIVE_TW, api=api)
    st = b.get_status()
    assert seen and seen[0] == "A123456789"
    assert st.ca_expiry_warning is True and st.ca_expired is False and st.ca_days_left == 10 and st.ca_expire_at

    api2 = _FakeShioajiAPI(signed=True)  # mock without get_ca_expiretime -> safe, no warning
    b2, _, _ = _tw_broker(monkeypatch, settings=LIVE_TW, api=api2)
    assert b2.get_status().ca_expiry_warning is False

    def _tw(h, m):
        return datetime(2026, 12, 7, h, m, tzinfo=TW_TZ).astimezone(timezone.utc)

    assert is_sinopac_maintenance_window(_tw(6, 30)) and not is_sinopac_maintenance_window(_tw(8, 1))

    db, md, live, eng = make_live_engine(tmp_path)
    pushed: list = []
    eng.on_notify_events = pushed.extend
    live.is_healthy = lambda: False  # type: ignore[method-assign]
    eng._in_broker_maintenance_window = lambda: True  # type: ignore[method-assign]
    ev = eng._report_broker_health_transition()
    assert ev["event"] == "broker_unhealthy_suppressed" and pushed == [] and eng._broker_was_unhealthy is False

    warn = {"event": "ca_expiry_warning", "account_id": "shioaji_tw_live", "reason": "x"}
    assert "CA 憑證即將到期" in (format_event_telegram_html(warn) or "")


# ---------------- P0-5 US account filter & cancel verification ----------------

def test_p0_5_us_list_trades_account_filter_and_cancel_failure():
    us = ShioajiUSBroker(AppSettings(broker_type="shioaji_live", shioaji_simulation=False), MarketDataProvider(enable_live_yahoo=False))
    mine, other = _trade("A", "Submitted", acct="H1", code="SMH"), _trade("B", "Submitted", acct="H2", code="SMH")
    us._connected, us._us_account = True, types.SimpleNamespace(account_id="H1")
    for account in (us._us_account, mine.order.account, other.order.account):
        account.account_type, account.broker_id, account.signed = "H", "test-branch", True
    us._api = types.SimpleNamespace(update_status=lambda acct=None: None, list_trades=lambda: [mine, other],
                                    cancel_order=lambda tr: types.SimpleNamespace(status=types.SimpleNamespace(status="Failed", msg="刪單失敗")))
    ok, trades = us._refresh_broker_trades()
    assert ok and [t.order.id for t in trades] == ["A"]
    ok_c, msg = us.cancel_order("A")
    assert ok_c is False and "刪單失敗" in msg
    assert us.cancel_order("B")[0] is False  # other account's order is never touched
    assert inspect_cancel_response(types.SimpleNamespace(status=types.SimpleNamespace(status="Cancelled", msg="")))[0] is True


# ---------------- P0-6 odd-lot streams, simtrade filter, pricing ----------------

def test_p0_6_odd_lot_streams_cache_separation_and_pricing(monkeypatch):
    b, api, _ = _tw_broker(monkeypatch)
    b.sync_subscriptions(["2330", "00878"], priority_symbols=["2330"], odd_lot_symbols=["2330"])
    odd_calls = [c for c in api.subscribe.call_args_list if c.kwargs.get("intraday_odd") is True]
    assert len(odd_calls) == 2  # odd Tick + odd BidAsk for 2330 only
    assert b.get_status().subscribed_count == 2 + 2

    # Budget: never exceed the slot limit (common = 1, odd-lot symbol = +2)
    b._subscription_limit = 4
    b.sync_subscriptions(["2330", "00878"], priority_symbols=["2330", "00878"], odd_lot_symbols=["2330", "00878"])
    assert b.get_status().subscribed_count <= 4

    common_before = b.get_quote("2330").price
    api.tick_cb(types.SimpleNamespace(code="2330", close=Decimal("1060"), open=Decimal("1000"), intraday_odd=True, simtrade=False))
    assert b.get_quote("2330").price == common_before  # odd print never overwrites the common book
    api.tick_cb(types.SimpleNamespace(code="2330", close=Decimal("1500"), open=Decimal("1000"), intraday_odd=True, simtrade=True))
    b._on_tw_bidask(types.SimpleNamespace(code="2330", intraday_odd=True, simtrade=True, bid_price=["1"], ask_price=["9999"], bid_volume=[1], ask_volume=[1]))
    b._on_tw_bidask(types.SimpleNamespace(code="2330", intraday_odd=True, simtrade=False, bid_price=["1055", "1050"], ask_price=["1065"], bid_volume=[30, 5], ask_volume=[12]))
    oq = b.get_odd_lot_quote("2330")
    assert oq is not None and oq.last == 1060.0 and oq.bid1 == 1055.0 and oq.ask1 == 1065.0 and oq.bid1_volume == 30

    fresh = dict(book_age_sec=5.0, trade_age_sec=5.0)
    assert odd_lot_limit_price("BUY", 100.3, 100.0, OddLotQuote("X", ask1=100.8, **fresh)) == 100.8
    assert odd_lot_limit_price("BUY", 100.3, 100.0, OddLotQuote("X", ask1=105.0, **fresh)) == pytest.approx(101.5)  # capped
    assert odd_lot_limit_price("SELL", 99.7, 100.0, OddLotQuote("X", bid1=99.5, **fresh)) == 99.5
    assert odd_lot_limit_price("SELL", 99.7, 100.0, OddLotQuote("X", bid1=90.0, **fresh)) == pytest.approx(99.0)  # fake limit-down bid
    assert odd_lot_limit_price("SELL", 99.7, 100.0, OddLotQuote("X", bid1=99.5, book_age_sec=999.0)) == 99.7  # stale book


# ---------------- P0-7 closing auction & no x1.10 band ----------------

def test_p0_7_closing_auction_and_contract_only_price_limits(tmp_path: Path):
    def _at(h, m):
        return get_tw_market_session(now_utc=datetime(2026, 12, 7, h, m, tzinfo=TW_TZ).astimezone(timezone.utc))

    assert _at(13, 27).is_closing_auction is True and _at(13, 27).can_execute_rth_now is True
    assert _at(13, 20).is_closing_auction is False and _at(13, 31).is_closing_auction is False

    eng = AccountManager(db_path=tmp_path / "g.db", enable_live_yahoo=False).get_account("paper_tw").engine
    eng.get_market_session = lambda *a, **k: _at(13, 27)  # type: ignore[method-assign]
    blk = eng._closing_auction_block("MKT", "ROD")
    assert blk is not None and blk.status == "rejected" and classify_rejection(blk.message, blk.error_code) == "market_closed"
    assert eng._closing_auction_block("LMT", "IOC") is not None
    assert eng._closing_auction_block("LMT", "ROD") is None

    # No hardcoded "reference x 1.10" fallback: only today's contract band is trusted
    assert eng._tw_mkt_buy_reserve_price("2330", 100.0) == 0.0
    eng.broker.get_price_limits = lambda sym: (90.0, 110.0)  # type: ignore[attr-defined]
    assert eng._tw_mkt_buy_reserve_price("2330", 100.0) == 110.0


# ---------------- (3) close-out vs intraday vanish ----------------

def test_close_out_expires_working_day_order_without_needs_review(tmp_path: Path, monkeypatch):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(CreateBotRequest(symbol="SMH", budget_usd=10000.0, tranche_weights=[25, 31, 44],
                                          buy_drops_pct=[0, 10, 20], immediate_first_tranche=True))
    o = db.list_open_orders()[0]
    o.submitted_et_date, o.created_at = "2026-12-04", "2026-12-04T15:00:00+00:00"  # 10:00 ET, Fri
    db.save_order(o)
    upd = live.order_updates[o.broker_order_id]
    upd.status, upd.filled_qty, upd.avg_fill_price = "partially_filled", 3, 100.0

    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 12, 4, 20, 30, tzinfo=timezone.utc))  # 15:30 ET
    eng.sync_broker_orders()
    assert db.get_order_by_id(o.id).status == "partially_filled"

    monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 12, 4, 21, 5, tzinfo=timezone.utc))  # 16:05 ET
    evs = eng.sync_broker_orders()
    after = db.get_order_by_id(o.id)
    assert after.status == "expired" and after.filled_quantity == 3
    assert any(e.get("event") == "order_expired" for e in evs)
    assert not any(e.get("event") == "order_needs_review" for e in evs)
    b = db.get_bot(bot.id)
    assert b.total_shares == 3 and b.tranches[0].status == "waiting"
    assert "收盤自然失效" in (format_event_telegram_html({**next(e for e in evs if e.get("event") == "order_expired"), "account_id": "shioaji_live"}) or "")
    # A dead DAY order is never cancel-retried afterwards
    cancels = MagicMock(return_value=(True, "x"))
    live.cancel_order = cancels  # type: ignore[method-assign]
    eng.sync_broker_orders()
    cancels.assert_not_called()


def test_intraday_vanished_order_still_goes_needs_review(tmp_path: Path):
    db, md, live, eng = make_live_engine(tmp_path)
    md.set_override("SMH", 100.0)
    bot = eng.create_bot(CreateBotRequest(symbol="SMH", budget_usd=10000.0, tranche_weights=[25, 31, 44],
                                          buy_drops_pct=[0, 10, 20], immediate_first_tranche=True))
    o = db.list_open_orders()[0]
    o.submitted_et_date = "2026-12-04"
    db.save_order(o)
    eng.get_market_session = lambda *a, **k: _frozen_session("rth", "2026-12-04")  # type: ignore[method-assign]
    live.order_updates.pop(o.broker_order_id)
    clock = {"t": 1000.0}
    eng._mono = lambda: clock["t"]  # type: ignore[method-assign]
    for t in (1000.0, 1060.0):
        clock["t"] = t
        eng.sync_broker_orders()
        assert db.get_order_by_id(o.id).status == "submitted"  # debounce: one blip is not an anomaly
    clock["t"] = 1130.0
    evs = eng.sync_broker_orders()
    assert db.get_order_by_id(o.id).status == "needs_review"
    assert any(e.get("event") == "order_needs_review" for e in evs)
    assert db.get_bot(bot.id).tranches[0].status == "unknown"


# ---------------- (4) rejection classes & protective exits ----------------

def test_rejection_classifier_categories():
    cases = {
        "非交易時間，委託失敗": "market_closed",
        "委託價格超過漲跌停": "out_of_price_band",
        "庫存不足無法賣出": "insufficient_sellable_qty",
        "可用餘額不足": "cash_or_quota_limit",
        "處置股票需預收款券": "disposition_prepay_required",
        "CA 憑證過期": "ca_expired",
        "Too many requests": "rate_limited",
        "INSUFFICIENT MARGIN #1": "other",
    }
    for msg, cat in cases.items():
        assert classify_rejection(msg) == cat, msg
    assert is_counting_rejection("other") and not is_counting_rejection("market_closed")


def test_buy_rejections_never_block_take_profit_or_trailing_exits(tmp_path: Path):
    db, md, live, eng, bot = _live_bot_with_shares(tmp_path)
    b = db.get_bot(bot.id)
    eng._record_bot_rejection(b, "可用餘額不足", side="BUY")  # non-counting
    assert b.consecutive_rejects == 0 and b.last_reject_category == "cash_or_quota_limit"
    for _ in range(3):
        eng._record_bot_rejection(b, "UNEXPECTED BROKER ERROR", side="BUY")
    db.save_bot(b)
    b = db.get_bot(bot.id)
    assert b.is_paused and b.pause_reason == "auto_reject_cooldown" and b.sell_reject_backoff_until is None

    n_before = len(live.placed_orders)
    md.set_override("SMH", 125.0)  # TP1 (+18%) hit while BUY side is cooling down
    eng.evaluate_all_bots()
    new = live.placed_orders[n_before:]
    assert any(r.action == "SELL" for r in new) and not any(r.action == "BUY" for r in new)

    # SELL rejections use their own short backoff and never pause the bot
    b2 = db.get_bot(bot.id)
    b2.is_paused, b2.status, b2.pause_reason = False, "holding", None
    for _ in range(5):
        eng._record_bot_rejection(b2, "UNEXPECTED SELL ERROR", side="SELL")
    assert b2.is_paused is False and b2.sell_consecutive_rejects == 5 and b2.sell_reject_backoff_until


# ---------------- (5) stream heartbeat: no-print / locked limit-down exits ----------------

def test_stale_no_print_quote_still_exits_when_stream_alive(tmp_path: Path):
    db, md, live, eng, bot = _live_bot_with_shares(tmp_path)
    eng.get_market_session = lambda *a, **k: _frozen_session("rth", "2026-12-04")  # type: ignore[method-assign]
    md.set_override("SMH", 125.0)
    base_get = live.get_quote
    live.get_quote = lambda s: base_get(s).model_copy(update={"is_stale": True, "rth_session_ready": False})  # type: ignore[method-assign]

    live.quote_liveness = lambda s: QuoteLiveness(stream_alive=False, stream_age_sec=999.0, symbol_session_today=True)  # type: ignore[method-assign]
    n0 = len(live.placed_orders)
    eng.evaluate_all_bots()
    assert len(live.placed_orders) == n0  # broker stream dead -> strictly blocked

    live.quote_liveness = lambda s: QuoteLiveness(stream_alive=True, stream_age_sec=2.0, symbol_session_today=True)  # type: ignore[method-assign]
    eng.evaluate_all_bots()
    new = live.placed_orders[n0:]
    assert new and all(r.action == "SELL" for r in new)

    halted = base_get("SMH").model_copy(update={"is_stale": True, "is_halted": True})
    assert eng._is_quote_exit_tradable(halted) is False  # halts still block


def test_locked_limit_down_with_zero_trades_prices_at_limit(monkeypatch):
    b, api, _ = _tw_broker(monkeypatch)
    c = api.ensure_tw_contract("2330", ref=1000.0, limit_up=1100.0, limit_down=900.0)
    c.update_date = b._today_tw_date_str()
    b._contract_cache["2330"] = c
    snap = types.SimpleNamespace(code="2330", close=1000.0, open=0.0, sell_price=900.0, buy_price=0.0,
                                 change_rate=0.0, change_price=0.0, ts=0)
    q = b._parse_snapshot_quote("2330", snap)
    assert q is not None and q.price == 900.0 and q.rth_session_ready is False
    live = b.quote_liveness("2330")
    assert live is not None and live.symbol_session_today is True


# ---------------- (6) typhoon / unscheduled closure ----------------

def test_typhoon_closure_detected_reservations_rolled_and_contract_loop_stopped(tmp_path: Path, monkeypatch):
    acct = AccountManager(db_path=tmp_path / "t.db", enable_live_yahoo=False).get_account("shioaji_tw_live")
    eng, db = acct.engine, acct.db
    typhoon = date(2026, 12, 7)
    assert is_twse_trading_day(typhoon)
    eng.broker.market_open_evidence = lambda: {"contract_fresh_today": False, "real_tick_after_open": False}  # type: ignore[attr-defined]
    eng.broker.probe_market_activity_today = lambda: False  # type: ignore[attr-defined]
    # Red-team P0-1: only a HEALTHY broker whose snapshot positively shows no trading may close the day
    eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
    db.save_compensation_order(QueuedCompensationOrder(
        id="comp-typhoon", source="spot", leg_type="spot", symbol="2330", action="BUY", quantity=1000,
        original_trigger_price=1000.0, reason="預約", target_et_date="2026-12-07", created_at="2026-12-04T08:00:00+00:00",
    ))
    try:
        sess = get_tw_market_session(now_utc=datetime(2026, 12, 7, 9, 3, tzinfo=TW_TZ).astimezone(timezone.utc))
        assert eng._apply_market_open_facts(sess).can_execute_rth_now is False  # nothing fires before open is proven
        monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 12, 7, 9, 3, tzinfo=TW_TZ).astimezone(timezone.utc))
        assert eng._update_tw_market_open_facts() == []  # still pending before 09:05

        monkeypatch.setattr(se_mod, "_utc_now", lambda: datetime(2026, 12, 7, 9, 6, tzinfo=TW_TZ).astimezone(timezone.utc))
        eng._tw_open_probe_last_mono = -1e9  # the 60 s snapshot throttle has elapsed
        evs = eng._update_tw_market_open_facts()
        assert evs and evs[0]["event"] == "market_closure_observed"
        assert not is_twse_trading_day(typhoon) and not is_twse_settlement_day(typhoon)
        comp = db.get_compensation_order("comp-typhoon")
        assert comp.status == "queued" and comp.target_et_date == "2026-12-08"  # rolled, never killed
        # T+2 skips the closure day (Fri 12/04 -> Tue 12/08 normally; now Wed 12/09)
        assert tw_equity_fill_settlement_date(datetime(2026, 12, 4, 10, 0, tzinfo=TW_TZ).isoformat()) == date(2026, 12, 9)
        # contract re-fetch loop stopped for the day
        assert eng.broker._contract_refetch_done_tw_date == eng.broker._today_tw_date_str()
        # stale-reservation expiry never kills a reservation targeted at an observed closure day
        comp.target_et_date = "2026-12-07"
        db.save_compensation_order(comp)
        eng.get_market_session = lambda *a, **k: _frozen_session("after_hours", "2026-12-08")  # type: ignore[method-assign]
        eng.process_compensation_queue()
        comp2 = db.get_compensation_order("comp-typhoon")
        assert comp2.status == "queued" and comp2.target_et_date == "2026-12-08"
        assert "臨時休市" in (format_event_telegram_html({**evs[0], "account_id": "shioaji_tw_live"}) or "")
    finally:
        unregister_observed_twse_closure(typhoon)

    assert decide_tw_market_open_state(datetime(2026, 12, 7, 9, 1, tzinfo=TW_TZ), contract_fresh_today=False, real_tick_after_open=True) == "open"
    assert decide_tw_market_open_state(datetime(2026, 12, 7, 9, 10, tzinfo=TW_TZ), contract_fresh_today=True, real_tick_after_open=False) == "pending"
    assert decide_tw_market_open_state(datetime(2026, 12, 7, 9, 16, tzinfo=TW_TZ), contract_fresh_today=True, real_tick_after_open=False, snapshot_today_activity=False) == "closed"


def test_real_tick_after_open_is_open_evidence(monkeypatch):
    b, api, _ = _tw_broker(monkeypatch)
    now_tw = datetime.now(TW_TZ)
    api.tick_cb(types.SimpleNamespace(code="2330", close=Decimal("1001"), open=Decimal("1000"), simtrade=True,
                                      datetime=now_tw.replace(hour=9, minute=1, tzinfo=None)))
    assert b.market_open_evidence()["real_tick_after_open"] is False  # simulated matching never counts
    api.tick_cb(types.SimpleNamespace(code="2330", close=Decimal("1001"), open=Decimal("1000"), simtrade=False,
                                      datetime=now_tw.replace(hour=9, minute=1, tzinfo=None)))
    assert b.market_open_evidence()["real_tick_after_open"] is True
    b.mark_market_closed_today()
    api.fetch_contracts = MagicMock()
    b._maybe_refresh_daily_contracts()
    api.fetch_contracts.assert_not_called()


def test_twse_calendar_no_partial_fallback_and_holiday_schedule_sync(monkeypatch):
    clear_dynamic_twse_calendar(2028)
    assert twse_calendar_source(2028) == "unknown"
    assert date(2028, 10, 10) not in get_twse_holidays(2028)  # no misleading solar-only guess table anymore
    payload = {"stat": "ok", "data": [
        ["開國紀念日", "2028-01-03", "一", "依規定放假"],
        ["農曆春節前最後交易日", "2028-01-24", "一", "最後交易日"],
        ["市場無交易，僅辦理結算交割作業", "2028-01-25", "二", "僅辦理結算交割"],
        ["春節", "1170126", "三", "放假"],
    ]}
    hol, so = parse_twse_holiday_schedule(payload)
    assert hol == {date(2028, 1, 3), date(2028, 1, 26)} and so == {date(2028, 1, 25)}
    try:
        set_dynamic_twse_calendar(2028, hol, so)
        assert twse_calendar_source(2028) == "dynamic"
        assert not is_twse_trading_day(date(2028, 1, 26)) and is_twse_trading_day(date(2028, 1, 24))
        assert not is_twse_trading_day(date(2028, 1, 25)) and is_twse_settlement_day(date(2028, 1, 25))
    finally:
        clear_dynamic_twse_calendar(2028)

    import httpx

    def _boom(*a, **k):
        raise httpx.ConnectError("offline")

    monkeypatch.setattr(httpx, "get", _boom)
    assert fetch_twse_holiday_schedule(2028, timeout_sec=0.1) is None  # safe degradation, never raises
