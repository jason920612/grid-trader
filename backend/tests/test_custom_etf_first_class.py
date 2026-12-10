"""Phase 11 Tests: Custom ETF first-class stock-like watchlist, 52W K-bars,
TW minimum-cost preview legs, zero-network watchlist safety, and passive subscriptions.
"""

from __future__ import annotations

from pathlib import Path

from backend.engine.account_manager import AccountManager
from backend.engine.strategy_engine import StrategyEngine
from backend.models import (
    CreateCustomETFRequest,
    CustomETFConstituentInput,
    PoolAllocation,
    Quote,
    TradeCustomETFRequest,
)


def _make_us_paper_engine(tmp_path: Path) -> StrategyEngine:
    tmp_path.mkdir(parents=True, exist_ok=True)
    mgr = AccountManager(db_path=tmp_path / "us_grid.db", enable_live_yahoo=False)
    eng = mgr.get_account("paper").engine
    eng.db.save_pools(PoolAllocation(broker_cash_usd=100_000.0, balance_confirmed=True))
    return eng


def _make_tw_paper_engine(tmp_path: Path) -> StrategyEngine:
    tmp_path.mkdir(parents=True, exist_ok=True)
    mgr = AccountManager(db_path=tmp_path / "tw_grid.db", enable_live_yahoo=False)
    eng = mgr.get_account("paper_tw").engine
    eng.db.save_pools(PoolAllocation(broker_cash_usd=2_000_000.0, balance_confirmed=True))
    return eng


def test_us_custom_etf_appears_in_watchlist_with_nav_sparkline_and_52w_kbars(tmp_path: Path):
    eng = _make_us_paper_engine(tmp_path)
    created = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="AI-PWR",
            name="AI 電力算力精選",
            theme_id="custom",
            theme_label="AI 電力",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0, name_zh="輝達"),
                CustomETFConstituentInput(symbol="SMH", target_weight_pct=50.0, name_zh="半導體ETF"),
            ],
        )
    )
    etf_id = created["id"]

    # 1. Watchlist includes the Custom ETF as a first-class item alongside regular stocks
    wl = eng.get_watchlist()
    etf_items = [w for w in wl if w.is_custom_etf and w.custom_etf_id == etf_id]
    assert len(etf_items) == 1
    item = etf_items[0]
    assert item.symbol == "AI-PWR"
    assert item.name_zh == "AI 電力算力精選"
    assert item.category == "custom_etf"
    assert item.constituent_count == 2
    assert item.price > 0
    assert item.quote_unavailable is False
    assert item.source == "custom_etf_nav"
    assert len(item.sparkline) >= 2
    assert item.high_52w > 0
    assert item.low_52w > 0

    # 2. K-bars endpoint returns 52W high/low/drawdown even on 30-day chart timeframe
    kb = eng.get_custom_etf_kbars(etf_id, days=30)
    assert kb is not None
    assert len(kb["bars"]) == 30
    assert kb["high_52w"] >= kb["stats"]["period_high"]
    assert 0 < kb["low_52w"] <= kb["stats"]["period_low"]
    assert kb["drawdown_pct"] <= 0.0

    # 3. Unheld Custom ETF constituents are included in passive subscription set (non-priority)
    all_subs, prio_subs = eng._collect_subscription_symbols()
    assert "NVDA" in all_subs and "SMH" in all_subs
    assert "NVDA" not in prio_subs and "SMH" not in prio_subs


def test_tw_custom_etf_watchlist_preview_includes_min_cost_leg_breakdown(tmp_path: Path):
    eng = _make_tw_paper_engine(tmp_path)
    eng.market_data.set_override("00878", 22.80)
    eng.market_data.set_override("2330", 1000.0)
    created = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="TW-CORE",
            name="台股雙核精選",
            theme_id="custom",
            theme_label="台股核心",
            constituents=[
                CustomETFConstituentInput(symbol="00878", target_weight_pct=50.0, name_zh="國泰永續高股息"),
                CustomETFConstituentInput(symbol="2330", target_weight_pct=50.0, name_zh="台積電"),
            ],
        )
    )
    etf_id = created["id"]

    # 1. Watchlist item has TW Custom ETF metadata
    wl = eng.get_watchlist()
    tw_etf_items = [w for w in wl if w.custom_etf_id == etf_id]
    assert len(tw_etf_items) == 1
    assert tw_etf_items[0].symbol == "TW-CORE"
    assert tw_etf_items[0].category == "custom_etf"

    # 2. Preview includes TW minimum-cost leg breakdown (`tw_lot_summary_zh`, `tw_saved_fee_twd`, `tw_legs`)
    # Budget NT$50,000 -> 50% to 00878 (~1,080 shares -> optimized to IntradayOdd split saving NT$18!)
    prev = eng.preview_custom_etf_trade(
        etf_id,
        TradeCustomETFRequest(action="BUY", budget_usd=50_000.0, tif="ROD", slippage_limit_pct=0.5),
    )
    leg_878 = next(lg for lg in prev["legs"] if lg["symbol"] == "00878")
    assert leg_878["planned_shares"] >= 1000
    assert leg_878.get("tw_lot_summary_zh")
    assert leg_878.get("tw_legs")
    # Wave 2 (B4): whole lots + odd remainder only — no minimum-fee odd-lot splitting, so nothing is "saved"
    assert float(leg_878.get("tw_saved_fee_twd") or 0.0) == 0.0

    # 3. Direct buy executes cleanly and updates held ETF status
    res = eng.trade_custom_etf(
        etf_id,
        TradeCustomETFRequest(action="BUY", budget_usd=50_000.0, tif="ROD", slippage_limit_pct=0.5),
    )
    assert res["filled_count"] >= 2
    # Held Custom ETF constituents are now promoted into priority subscriptions!
    all_subs, prio_subs = eng._collect_subscription_symbols()
    assert "00878" in prio_subs and "2330" in prio_subs
    assert "00878" in all_subs and "2330" in all_subs


def test_non_paper_custom_etf_watchlist_flags_unverified_nav_as_quote_unavailable(tmp_path: Path):
    """Non-paper accounts must NEVER emit fake/placeholder prices or 52W highs in watchlist for unverified Custom ETFs."""
    eng = _make_us_paper_engine(tmp_path)
    created = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="LIVE-AI",
            name="實盤AI組合",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
            ],
        )
    )
    etf_id = created["id"]

    # Simulate non-paper broker with static snapshot quotes (no real live quote yet)
    eng._is_paper_broker = lambda: False  # type: ignore[method-assign]
    eng.broker.get_quote = lambda sym: Quote(  # type: ignore[method-assign]
        symbol=sym,
        price=100.0,
        prev_close=100.0,
        change_pct=0.0,
        high_52w=0.0,
        low_52w=0.0,
        drawdown_pct=0.0,
        timestamp="2026-10-08T14:00:00+00:00",
        source="snapshot",
        is_stale=True,
        high_52w_is_live=False,
    )

    wl = eng.get_watchlist()
    etf_wl = next(w for w in wl if w.custom_etf_id == etf_id)
    assert etf_wl.quote_unavailable is True
    assert etf_wl.source == "snapshot"
    assert etf_wl.sparkline == []
    assert etf_wl.high_52w == 0.0
    assert etf_wl.low_52w == 0.0


def test_p2_3_case_a_missing_base_prices_unverified_and_auto_seed_on_recovery(tmp_path: Path):
    """P2-3 Case A: ETF created while quotes are unavailable has empty `base_prices`, MUST be marked
    `nav_verified=False`, return `0.0` for 52W high/low/drawdown across ALL timeframes (30/90/250d)
    and watchlist, and auto-seed `base_prices` cleanly keeping NAV=100.0 once live quotes recover!
    """
    eng = _make_us_paper_engine(tmp_path)
    # Create ETF while quotes are unavailable (simulate non-paper broker returning snapshot price=0)
    eng._is_paper_broker = lambda: False  # type: ignore[method-assign]
    live_prices = {"NVDA": 0.0, "MSFT": 0.0}

    def _mock_quote(sym: str) -> Quote:
        p = live_prices.get(sym, 0.0)
        return Quote(
            symbol=sym,
            price=p,
            prev_close=p,
            change_pct=0.0,
            high_52w=p * 1.1 if p > 0 else 0.0,
            low_52w=p * 0.9 if p > 0 else 0.0,
            drawdown_pct=0.0,
            timestamp="2026-10-08T14:00:00+00:00",
            source="shioaji_us" if p > 0 else "snapshot",
            is_stale=(p <= 0),
            high_52w_is_live=(p > 0),
        )

    eng.broker.get_quote = _mock_quote  # type: ignore[method-assign]
    eng.broker.get_cached_quote_with_age = lambda sym: (_mock_quote(sym), 0.0) if live_prices.get(sym, 0.0) > 0 else (None, 9999.0)  # type: ignore[attr-defined]
    eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]

    created = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="NOBASE-1",
            name="無基準價測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
            ],
        )
    )
    etf_id = created["id"]
    assert created["base_prices"] == {}
    assert created["nav_verified"] is False

    # Seed simulated historical bars into Yahoo cache to mimic recovered chart history while base_prices still {}
    for sym in ("NVDA", "MSFT"):
        bars = eng.market_data.get_simulated_kbars_direct(sym, 260, apply_override=False)
        eng.market_data._kbar_cache[sym] = (1e12, bars)

    # Quotes recover -> BEFORE auto-seed, `base_prices` is still empty so NAV is unverified AND 52W metrics MUST be 0.0!
    live_prices["NVDA"] = 140.0
    live_prices["MSFT"] = 420.0
    wl_before = eng.get_watchlist()
    wl_item = next(w for w in wl_before if w.custom_etf_id == etf_id)
    assert wl_item.quote_unavailable is True
    assert wl_item.high_52w == 0.0
    assert wl_item.drawdown_pct == 0.0
    assert wl_item.sparkline == []

    for tf_days in (30, 90, 250):
        kb = eng.get_custom_etf_kbars(etf_id, days=tf_days)
        assert kb is not None
        assert kb["uses_base_prices"] is False
        assert kb["high_52w"] == 0.0
        assert kb["low_52w"] == 0.0
        assert kb["drawdown_pct"] == 0.0

    # Background monitor (`evaluate_all_bots`) auto-seeds base_prices cleanly without jumping NAV!
    eng.evaluate_all_bots()
    seeded_etf = eng.db.get_custom_etf_checked(etf_id)
    assert seeded_etf is not None
    assert seeded_etf.base_prices == {"NVDA": 140.0, "MSFT": 420.0}
    assert seeded_etf.base_nav == 100.0


def test_p2_3_case_b_partial_cached_bars_returns_empty_sparkline_and_zero_52w(tmp_path: Path):
    """P2-3 Case B: If only 1 of 2 constituents has cached bars (50% coverage), watchlist MUST NOT
    mix partial-weight K-bars with full-weight NAV (returns empty sparkline & 0.0 for 52W high/low/dd)!
    """
    eng = _make_us_paper_engine(tmp_path)
    created = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="PART-50",
            name="半快取覆蓋測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
            ],
        )
    )
    etf_id = created["id"]

    # Populate real cache ONLY for NVDA (50% weight); leave MSFT empty!
    nvda_bars = eng.market_data.get_simulated_kbars_direct("NVDA", 260, apply_override=False)
    eng.market_data._kbar_cache["NVDA"] = (1e12, nvda_bars)
    eng.market_data._kbar_cache.pop("MSFT", None)

    wl = eng.get_watchlist()
    wl_item = next(w for w in wl if w.custom_etf_id == etf_id)
    assert wl_item.quote_unavailable is False
    assert wl_item.sparkline == []
    assert wl_item.high_52w == 0.0
    assert wl_item.low_52w == 0.0
    assert wl_item.drawdown_pct == 0.0


def test_p2_5_and_p3_2_and_p3_5_ticker_collision_tw_wording_and_live_nav_52w_fold(tmp_path: Path):
    """P2-5: Reject ETF tickers matching constituents, built-in catalog, or TW numeric codes;
    P3-2: Taiwan off-hours Custom ETF queued receipt & abort messages use 台股/台幣 (zero 美股/美元);
    P3-5: `get_custom_etf_kbars` folds live `virtual_nav` into `high_52w`/`low_52w`/`drawdown_pct`.
    """
    import pytest
    from backend.models import UpdateCustomETFRequest

    eng_us = _make_us_paper_engine(tmp_path / "us_col")
    # Matches constituent NVDA -> rejected
    with pytest.raises(ValueError, match="成分股代號相同"):
        eng_us.create_custom_etf(
            CreateCustomETFRequest(
                ticker="NVDA",
                name="同名碰撞",
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
                ],
            )
        )
    # Matches built-in watchlist catalog SMH -> rejected
    with pytest.raises(ValueError, match="內建市場標的"):
        eng_us.create_custom_etf(
            CreateCustomETFRequest(
                ticker="SMH",
                name="內建碰撞",
                constituents=[
                    CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
                ],
            )
        )
    # Update adding constituent with same symbol as ETF ticker -> rejected
    valid_us = eng_us.create_custom_etf(
        CreateCustomETFRequest(
            ticker="AMD",
            name="合法測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
            ],
        )
    )
    with pytest.raises(ValueError, match="本身代號"):
        eng_us.update_custom_etf(
            valid_us["id"],
            UpdateCustomETFRequest(
                constituents=[
                    CustomETFConstituentInput(symbol="AMD", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="MSFT", target_weight_pct=50.0),
                ]
            ),
        )

    # P3-5: Seed fixed historical bars where max high < live_nav (e.g. off-hours live NAV above last bar high),
    # verify `get_custom_etf_kbars` folds live_nav into `high_52w` identically to `get_watchlist()`!
    for sym in ("NVDA", "MSFT"):
        pre_bars = eng_us.market_data.get_simulated_kbars_direct(sym, 260, apply_override=False)
        eng_us.market_data._kbar_cache[sym] = (1e12, pre_bars)
    eng_us.market_data.set_override("NVDA", 10_000.0)
    eng_us.market_data.set_override("MSFT", 10_000.0)
    kb_live = eng_us.get_custom_etf_kbars(valid_us["id"], days=30)
    wl_live = next(w for w in eng_us.get_watchlist() if w.custom_etf_id == valid_us["id"])
    assert kb_live is not None
    assert kb_live["high_52w"] == kb_live["virtual_nav"]
    assert kb_live["high_52w"] == wl_live.high_52w
    assert kb_live["drawdown_pct"] == 0.0
    assert wl_live.drawdown_pct == 0.0

    # TW numeric ticker rejected + P3-2 Taiwan off-hours queued wording uses 台股/台幣!
    eng_tw = _make_tw_paper_engine(tmp_path / "tw_col")
    with pytest.raises(ValueError, match="純數字上市櫃"):
        eng_tw.create_custom_etf(
            CreateCustomETFRequest(
                ticker="2881",
                name="數字代號禁止",
                constituents=[
                    CustomETFConstituentInput(symbol="2330", target_weight_pct=50.0),
                    CustomETFConstituentInput(symbol="0050", target_weight_pct=50.0),
                ],
            )
        )
    tw_etf = eng_tw.create_custom_etf(
        CreateCustomETFRequest(
            ticker="TW-QMSG",
            name="台股預約文案測試",
            constituents=[
                CustomETFConstituentInput(symbol="2330", target_weight_pct=50.0),
                CustomETFConstituentInput(symbol="0050", target_weight_pct=50.0),
            ],
        )
    )
    q_res = eng_tw.trade_custom_etf(
        tw_etf["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=200_000.0, tif="ROD", queue_for_open=True),
        idempotency_key="tw-qmsg-1",
    )
    assert q_res["queued"] is True
    # TW queued baskets go out from 08:30 as ROD at today's reference price: no US 正規盤 / open buffer wording
    assert "台股預約佇列" in q_res["message"] and "08:30" in q_res["message"] and "ROD" in q_res["message"]
    assert "美股" not in q_res["message"] and "正規" not in q_res["message"] and "緩衝" not in q_res["message"]
    abort_msg = eng_tw._format_etf_basket_message("TW-QMSG", 2, 0, 1, "cash_mismatch")
    assert "台幣" in abort_msg and "美元" not in abort_msg


def test_r2_p2_a_partial_base_prices_unverified_until_auto_seeded_and_accurate_nav(tmp_path: Path):
    """Phase 11 R2 P2-A: An ETF created when only SOME constituents have quotes (NVDA 10%=$100, MSFT 90%=no quote)
    MUST report `nav_verified=False` (and `quote_unavailable=True`, `52W=0.0` in watchlist) until fully seeded,
    MUST auto-seed in `evaluate_all_bots()` once all quotes recover, and MUST then reflect accurate weighted NAV
    (MSFT 2x -> 190.0; NVDA 2x -> 110.0), and MUST also allow weight edits once all quotes recover!
    """
    import pytest
    from backend.models import UpdateCustomETFRequest

    mgr = AccountManager(db_path=tmp_path / "r2_p2a.db", enable_live_yahoo=False)
    eng = mgr.get_account("shioaji_sim").engine
    eng.market_data.enable_live_yahoo = False
    live_prices: dict[str, float] = {"NVDA": 100.0, "MSFT": 0.0}

    def _mock_quote(sym: str) -> Quote:
        p = live_prices.get(sym, 0.0)
        return Quote(
            symbol=sym,
            price=p,
            prev_close=p,
            change_pct=0.0,
            high_52w=p * 1.1 if p > 0 else 0.0,
            low_52w=p * 0.9 if p > 0 else 0.0,
            drawdown_pct=0.0,
            timestamp="2026-10-08T14:00:00+00:00",
            source="shioaji_us" if p > 0 else "snapshot",
            is_stale=(p <= 0),
            high_52w_is_live=(p > 0),
        )

    eng.broker.get_quote = _mock_quote  # type: ignore[method-assign]
    eng.broker.get_cached_quote_with_age = (  # type: ignore[attr-defined]
        lambda sym: (_mock_quote(sym), 0.0) if live_prices.get(sym, 0.0) > 0 else (None, 9999.0)
    )
    eng.broker.prefetch_quotes = lambda syms: None  # type: ignore[method-assign]
    eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]

    # Seed historical bars in Yahoo cache
    for sym in ("NVDA", "MSFT"):
        bars = eng.market_data.get_simulated_kbars_direct(sym, 260, apply_override=False)
        eng.market_data._kbar_cache[sym] = (1e12, bars)

    created = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="PART-BP",
            name="部分基準價測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=10.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=90.0),
            ],
        )
    )
    etf_id = created["id"]
    assert created["base_prices"] == {"NVDA": 100.0}
    assert created["nav_verified"] is False
    assert "MSFT" in created["nav_unverified_reason"]

    # MSFT recovers to $100, and even if MSFT jumps to $200 BEFORE auto-seed, NAV MUST remain unverified!
    live_prices["MSFT"] = 200.0
    dash_unseeded = eng.list_custom_etfs()[0]
    assert dash_unseeded["nav_verified"] is False
    wl_unseeded = next(w for w in eng.get_watchlist() if w.custom_etf_id == etf_id)
    assert wl_unseeded.quote_unavailable is True
    assert wl_unseeded.high_52w == 0.0
    assert wl_unseeded.drawdown_pct == 0.0

    # Reset MSFT to $100 (NVDA=$100) and run background monitor -> auto-seeds partial base_prices cleanly!
    live_prices["MSFT"] = 100.0
    eng.evaluate_all_bots()
    seeded_db = eng.db.get_custom_etf_checked(etf_id)
    assert seeded_db is not None
    assert seeded_db.base_prices == {"NVDA": 100.0, "MSFT": 100.0}
    assert seeded_db.base_nav == pytest.approx(100.0, abs=0.01)

    dash_seeded = eng.list_custom_etfs()[0]
    assert dash_seeded["nav_verified"] is True
    assert dash_seeded["virtual_nav"] == pytest.approx(100.0, abs=0.01)

    # MSFT (90%) doubles to $200 while NVDA (10%) stays $100 -> NAV = 190.0 (verified) in BOTH dashboard & watchlist!
    live_prices["MSFT"] = 200.0
    dash_msft2x = eng.list_custom_etfs()[0]
    wl_msft2x = next(w for w in eng.get_watchlist() if w.custom_etf_id == etf_id)
    assert dash_msft2x["nav_verified"] is True
    assert dash_msft2x["virtual_nav"] == pytest.approx(190.0, abs=0.01)
    assert wl_msft2x.quote_unavailable is False
    assert wl_msft2x.price == pytest.approx(190.0, abs=0.01)

    # NVDA (10%) doubles to $200 while MSFT (90%) returns to $100 -> NAV = 110.0 (verified) in BOTH!
    live_prices["NVDA"] = 200.0
    live_prices["MSFT"] = 100.0
    dash_nvda2x = eng.list_custom_etfs()[0]
    wl_nvda2x = next(w for w in eng.get_watchlist() if w.custom_etf_id == etf_id)
    assert dash_nvda2x["nav_verified"] is True
    assert dash_nvda2x["virtual_nav"] == pytest.approx(110.0, abs=0.01)
    assert wl_nvda2x.price == pytest.approx(110.0, abs=0.01)

    # Also verify ALL 3 recovery paths when the priced 10% constituent (NVDA) DOUBLES BEFORE MSFT (90%) recovers!
    # Unanchored MSFT (90%) MUST be weighted at neutral 1.0x so NAV is 110.0 (+10%) — NEVER inflated to 200.0 (+100%)!
    # Path 1: Automatic seeding via `evaluate_all_bots()`
    live_prices["NVDA"] = 100.0
    live_prices["MSFT"] = 0.0
    etf_auto = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="PART-AUTO",
            name="部分基準價自動恢復測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=10.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=90.0),
            ],
        )
    )
    live_prices["NVDA"] = 200.0  # 10% holding doubles BEFORE MSFT recovers!
    before_auto = next(e for e in eng.list_custom_etfs() if e["id"] == etf_auto["id"])
    assert before_auto["nav_verified"] is False
    assert before_auto["virtual_nav"] == pytest.approx(110.0, abs=0.01)
    assert before_auto["nav_return_pct"] == pytest.approx(10.0, abs=0.01)
    live_prices["MSFT"] = 400.0
    eng.evaluate_all_bots()
    after_auto = next(e for e in eng.list_custom_etfs() if e["id"] == etf_auto["id"])
    assert after_auto["nav_verified"] is True
    assert after_auto["base_nav"] == pytest.approx(110.0, abs=0.01)
    assert after_auto["virtual_nav"] == pytest.approx(110.0, abs=0.01)
    assert after_auto["nav_return_pct"] == pytest.approx(10.0, abs=0.01)
    assert after_auto["base_prices"] == {"NVDA": 200.0, "MSFT": 400.0}

    # Path 2: Lazy-seed recovery via `trade_custom_etf()` (Paper engine so trade executes immediately off-hours)
    eng_tr = _make_us_paper_engine(tmp_path / "r3_p2a_trade")
    eng_tr.market_data.set_override("NVDA", 100.0)
    etf_tr = eng_tr.create_custom_etf(
        CreateCustomETFRequest(
            ticker="PART-TRD",
            name="部分基準價交易恢復測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=10.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=90.0),
            ],
        )
    )
    # Simulate partial base_prices (MSFT unquoted at creation)
    etf_tr_obj = eng_tr.db.get_custom_etf_checked(etf_tr["id"])
    assert etf_tr_obj is not None
    etf_tr_obj.base_prices = {"NVDA": 100.0}
    eng_tr.db.save_custom_etf(etf_tr_obj)
    eng_tr.market_data.set_override("NVDA", 200.0)
    eng_tr.market_data.set_override("MSFT", 400.0)
    before_tr = next(e for e in eng_tr.list_custom_etfs() if e["id"] == etf_tr["id"])
    assert before_tr["nav_verified"] is False
    assert before_tr["virtual_nav"] == pytest.approx(110.0, abs=0.01)
    tr_res = eng_tr.trade_custom_etf(
        etf_tr["id"],
        TradeCustomETFRequest(action="BUY", budget_usd=5_000.0),
        idempotency_key="r3-p2a-trade-1",
    )
    assert tr_res["etf"]["nav_verified"] is True
    assert tr_res["etf"]["base_nav"] == pytest.approx(110.0, abs=0.01)
    assert tr_res["etf"]["virtual_nav"] == pytest.approx(110.0, abs=0.01)
    assert tr_res["etf"]["nav_return_pct"] == pytest.approx(10.0, abs=0.01)
    assert tr_res["etf"]["base_prices"] == {"NVDA": 200.0, "MSFT": 400.0}

    # Path 3: Recovery via weight edit (`update_custom_etf`) when priced 10% constituent doubled before MSFT recovered!
    live_prices["NVDA"] = 140.0
    live_prices["MSFT"] = 0.0
    created2 = eng.create_custom_etf(
        CreateCustomETFRequest(
            ticker="PART-EDIT",
            name="部分基準價編輯恢復測試",
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=10.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=90.0),
            ],
        )
    )
    assert created2["nav_verified"] is False
    live_prices["NVDA"] = 280.0  # 10% holding doubles BEFORE MSFT recovers!
    live_prices["MSFT"] = 420.0
    edited2 = eng.update_custom_etf(
        created2["id"],
        UpdateCustomETFRequest(
            constituents=[
                CustomETFConstituentInput(symbol="NVDA", target_weight_pct=20.0),
                CustomETFConstituentInput(symbol="MSFT", target_weight_pct=80.0),
            ]
        ),
    )
    assert edited2 is not None
    assert edited2["nav_verified"] is True
    assert edited2["base_nav"] == pytest.approx(110.0, abs=0.01)
    assert edited2["virtual_nav"] == pytest.approx(110.0, abs=0.01)
    assert edited2["nav_return_pct"] == pytest.approx(10.0, abs=0.01)
    assert edited2["base_prices"] == {"NVDA": 280.0, "MSFT": 420.0}


def test_r2_p3_2_shioaji_batch_snapshot_failure_never_falls_back_to_per_symbol_get_quote(tmp_path: Path):
    """Phase 11 R2 P3-2: On healthy Shioaji US & TW brokers, `_prefetch_and_read_etf_quotes_bounded()`
    MUST NEVER fall back to per-symbol `broker.get_quote(s)` calls (whether batch `prefetch_quotes`
    raises OR swallows a snapshot error internally)!
    """
    import time

    mgr = AccountManager(db_path=tmp_path / "r2_p32.db", enable_live_yahoo=False)
    for acct_id, syms, cached_sym, cached_px in (
        ("shioaji_sim", ["NVDA", "MSFT", "AVGO"], "NVDA", 135.5),
        ("shioaji_tw_sim", ["2330", "2317", "0050"], "2330", 1050.0),
    ):
        eng = mgr.get_account(acct_id).engine
        eng.market_data.enable_live_yahoo = False
        eng.broker.is_healthy = lambda: True  # type: ignore[method-assign]
        now_m = time.monotonic()
        eng.broker._snap_cache[cached_sym] = (  # type: ignore[attr-defined]
            now_m,
            Quote(
                symbol=cached_sym,
                price=cached_px,
                prev_close=cached_px,
                change_pct=0.0,
                high_52w=cached_px,
                low_52w=cached_px,
                drawdown_pct=0.0,
                timestamp="2026-10-08T14:00:00+00:00",
                source="shioaji_tw" if acct_id == "shioaji_tw_sim" else "shioaji_us",
                is_stale=False,
                high_52w_is_live=True,
            ),
        )
        get_quote_calls: list[str] = []

        def _spy_get_quote(sym: str, _calls: list[str] = get_quote_calls) -> Quote:
            _calls.append(sym)
            raise AssertionError(f"Per-symbol broker.get_quote({sym}) MUST NOT be called!")

        eng.broker.get_quote = _spy_get_quote  # type: ignore[method-assign]

        # Case 1: batch prefetch raises (e.g. rate limit / network error)
        def _fail_prefetch(_syms: list[str]) -> None:
            raise RuntimeError("429 Too Many Requests")

        eng.broker.prefetch_quotes = _fail_prefetch  # type: ignore[method-assign]
        q_map1 = eng._prefetch_and_read_etf_quotes_bounded(syms)
        assert get_quote_calls == []
        assert q_map1[cached_sym].price == cached_px

        # Case 2: batch prefetch catches error internally and returns None leaving other symbols uncached
        eng.broker.prefetch_quotes = lambda _syms: None  # type: ignore[method-assign]
        q_map2 = eng._prefetch_and_read_etf_quotes_bounded(syms)
        assert get_quote_calls == []
        assert q_map2[cached_sym].price == cached_px
        assert set(q_map2.keys()) == set(syms)


