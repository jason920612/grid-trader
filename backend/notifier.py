"""Optional Telegram Bot push notification sender with strict HTML escaping & event formatting."""

from __future__ import annotations

import asyncio
import html
import logging
from typing import Any, Optional

import httpx

from .models import AppSettings

logger = logging.getLogger("gridtrader.notifier")


def esc(val: Any) -> str:
    """Safely escape dynamic values for Telegram HTML parse_mode (prevents <=, <, >, & rejections)."""
    return html.escape(str(val if val is not None else ""), quote=False)


_ACCOUNT_BADGE_MAP: dict[str, str] = {
    "paper": "紙上模擬",
    "shioaji_sim": "永豐模擬",
    "shioaji_live": "🔴 永豐實盤",
    "ibkr": "🟣 IBKR",
    "paper_tw": "台股紙上模擬",
    "shioaji_tw_sim": "永豐台股模擬",
    "shioaji_tw_live": "🔴 永豐台股實盤",
}

_TW_ACCOUNT_IDS = frozenset({"paper_tw", "shioaji_tw_sim", "shioaji_tw_live"})
_LIVE_ACCOUNT_IDS = frozenset({"shioaji_live", "shioaji_tw_live"})
_PAPER_ACCOUNT_IDS = frozenset({"paper", "paper_tw"})
_SIM_ACCOUNT_IDS = frozenset({"paper", "paper_tw", "shioaji_sim", "shioaji_tw_sim"})


def _broker_check_place(acct_id: str) -> str:
    """Where the user double-checks an order: the SinoPac app only shows real SinoPac orders (never paper,
    SinoPac simulation or IBKR)."""
    if acct_id in _LIVE_ACCOUNT_IDS:
        return "永豐大戶投 App"
    if acct_id == "ibkr":
        return "IBKR 交易平台"
    return "App 歷史委託"


def format_event_telegram_html(ev: dict[str, Any]) -> Optional[str]:
    """Format an engine event dict into an HTML-safe Telegram message, or None if not alert-worthy."""
    body = _format_event_body(ev)
    if not body:
        return None
    acct_id = str(ev.get("account_id") or "").strip()
    acct_label = str(ev.get("account_label") or "").strip()
    if acct_id or acct_label:
        badge = acct_label or _ACCOUNT_BADGE_MAP.get(acct_id, acct_id)
        if acct_id in _LIVE_ACCOUNT_IDS and "🔴" not in badge:
            badge = f"🔴 {badge}"
        elif acct_id == "ibkr" and "🟣" not in badge:
            badge = f"🟣 {badge}"
        return f"<b>【{esc(badge)}】</b>\n{body}"
    return body


def _format_event_body(ev: dict[str, Any]) -> Optional[str]:
    kind = ev.get("event")
    acct_id = str(ev.get("account_id") or "").strip()
    is_tw = acct_id in _TW_ACCOUNT_IDS
    is_paper = acct_id in _PAPER_ACCOUNT_IDS
    cur = "NT$" if is_tw else "$"
    ccy_zh = "台幣" if is_tw else "美元"
    mkt_zh = "台股" if is_tw else "美股"
    # Paper fills are local simulation: never claim an order reached a broker
    broker_zh = "模擬撮合" if is_paper else "券商"
    pool_zh = "模擬交割戶" if acct_id in _SIM_ACCOUNT_IDS else "交割戶"
    queued_exec_zh = "08:30 起掛出 ROD 限價單" if is_tw else "美股正規盤開盤後以限價送出"
    if kind == "compensation_queued":
        comp = ev.get("compensation") or {}
        return (
            f"<b>[{'台股預約委託排隊' if is_tw else '非正規盤補償排隊'}]</b> {esc(comp.get('symbol'))} "
            f"{esc(comp.get('action'))} {esc(comp.get('quantity'))}股\n"
            f"預計執行：{esc(comp.get('scheduled_open_tw'))}（{queued_exec_zh}，未成交每日續掛）\n"
            f"說明：{esc(comp.get('reason'))}"
        )
    if kind == "manual_intent_rolled":
        comp = ev.get("compensation") or {}
        return f"<b>[手動委託未成交 · 次一交易日自動續掛]</b> {esc(comp.get('symbol'))} {esc(ev.get('reason', ''))}"
    if kind == "manual_intent_expired":
        return f"<b>[⏳ 手動委託已達 30 個交易日有效期 · 自動過期]</b> {esc(ev.get('symbol'))} {esc(ev.get('reason', ''))}"
    if kind == "trailing_exit_started":
        return f"<b>[🛡️ 移動停利出場中]</b> {esc(ev.get('bot_name') or ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "trailing_exit_reverted":
        return f"<b>[✅ 站回停利線 · 撤回出場續抱]</b> {esc(ev.get('bot_name') or ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "disposition_buy_hold":
        return f"<b>[⚠️ 處置股暫停買進 · 意圖保留]</b> {esc(ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "disposition_buy_resumed":
        return f"<b>[✅ 解除處置 · 自動恢復買進]</b> {esc(ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "disposition_reserve_failed":
        return f"<b>[🚨 處置股預收券失敗 · 賣單未送出]</b> {esc(ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "ex_dividend_adjusted":
        return f"<b>[💰 除息價位等比換算]</b> {esc(ev.get('bot_name') or ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "corporate_action_paused":
        return f"<b>[⚠️ 除權／股數變動 · 機器人已暫停待確認]</b> {esc(ev.get('bot_name') or ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "corporate_action_buy_paused":
        return f"<b>[⚠️ 參考價異動未列預告 · 僅暫停買進（停利照常）]</b> {esc(ev.get('bot_name') or ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "compensation_waiting_retry":
        it = ev.get("item") or {}
        return f"<b>[⏳ 排隊意圖保留 · 稍後自動重試]</b> {esc(it.get('symbol') or ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "compensation_expired":
        it = ev.get("item") or {}
        if ev.get("stale"):
            title = "⚠️ 預約開盤單逾期失效 · 未送單"
        elif str(it.get("action") or "").upper() == "BUY":
            title = "開盤買進補償收盤過期"
        else:
            title = "當日鎖價賣單收盤過期"
        return f"<b>[{title}]</b> {esc(it.get('symbol'))} {esc(it.get('resolution_note'))}"
    if kind == "trailing_stop_comp_released":
        it = ev.get("item") or {}
        return f"<b>[移動停利開盤站回 · 續抱追蹤]</b> {esc(it.get('symbol'))} {esc(it.get('resolution_note'))}"
    if kind == "order_staged":
        return f"<b>[逼近預掛 · 暫佔圈存]</b> {esc(ev.get('symbol'))} {esc(ev.get('leg'))} {esc(ev.get('reason'))}"
    if kind == "order_withdrawn":
        return f"<b>[拉遠自動撤單 · 釋放圈存]</b> {esc(ev.get('symbol'))} {esc(ev.get('leg'))} {esc(ev.get('reason'))}"
    if kind == "order_submitted":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[{'模擬委託已掛出' if is_paper else '券商委託已送出'} · 等待成交]</b> {esc(ord_d.get('symbol'))} "
            f"{esc(ord_d.get('action'))} {esc(ord_d.get('quantity'))} 股 @ 限價 {cur}{float(ord_d.get('limit_price') or 0):.2f}"
        )
    if kind == "order_partial_filled":
        ord_d = ev.get("order") or {}
        p = float(ord_d.get("fill_price") or ord_d.get("limit_price") or 0)
        return (
            f"<b>[{broker_zh}部分成交回報]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"累計 {esc(ord_d.get('filled_quantity', 0))}/{esc(ord_d.get('quantity'))} 股 @ {cur}{p:.2f}"
        )
    if kind == "order_cancelled":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[{'模擬委託' if is_paper else '券商委託'}已撤單／過期]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"{esc(ord_d.get('quantity'))} 股（{esc(ev.get('reason', ''))}）"
        )
    if kind == "order_filled":
        ord_d = ev.get("order") or {}
        p = float(ord_d.get("fill_price") or ord_d.get("limit_price") or 0)
        lt = str(ord_d.get("leg_type") or "")
        if lt == "custom_etf":
            lbl = "🏛️ 自組 ETF 成交"
        elif lt == "spot":
            lbl = "現股手動成交"
        else:
            lbl = "寬網格自動成交"
        return (
            f"<b>[{lbl}]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"{esc(ord_d.get('quantity'))} 股 @ {cur}{p:.2f}\n"
            f"金額：{cur}{float(ord_d.get('notional_usd') or 0):,.2f}（費用 {cur}{float(ord_d.get('fee_usd') or 0):.2f}）"
        )
    if kind == "order_unknown":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[⚠️ 委託狀態不明 · 已鎖定批次]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"{esc(ord_d.get('quantity'))} 股\n說明：{esc(ev.get('reason') or ord_d.get('note'))}"
        )
    if kind == "order_needs_review":
        ord_d = ev.get("order") or {}
        reason = str(ev.get("reason") or "")
        cancel = ev.get("cancel_unverified") or ord_d.get("review_kind") == "cancel_unverified"
        automatic = (cancel or ev.get("auto_reconcile") or "重新核對" in reason or "會繼續核對" in reason
                     or ord_d.get("review_kind") == "price_conflict")
        automatic = automatic and not (ev.get("cross_day") or "跨日" in reason or "人工" in reason)
        title = "委託成交價待自動核對" if automatic else "跨日未決委託 · 需人工核對"
        if automatic and cancel:
            title = "委託撤單結果待自動核對"
        return (
            f"<b>[⚠️ {title}]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"{esc(ord_d.get('quantity'))} 股（單號 {esc(ord_d.get('broker_order_id') or ord_d.get('id'))}）\n"
            f"說明：{esc(ev.get('reason', ''))}"
        )
    if kind == "order_expired":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[收盤自然失效 · 已本機結案]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"已成交 {esc(ord_d.get('filled_quantity', 0))}/{esc(ord_d.get('quantity'))} 股 @ 限價 "
            f"{cur}{float(ord_d.get('limit_price') or 0):.2f}\n說明：{esc(ev.get('reason', ''))}"
        )
    if kind == "market_closure_observed":
        return f"<b>[🌀 偵測到{mkt_zh}臨時休市 · 預約單已順延]</b> {esc(ev.get('reason', ''))}"
    if kind == "market_closure_recovered":
        return f"<b>[✅ {mkt_zh}今日實際有開市 · 已撤銷休市判定並恢復]</b> {esc(ev.get('reason', ''))}"
    if kind == "ca_expiry_warning":
        return f"<b>[⚠️ 永豐 CA 憑證即將到期]</b> {esc(ev.get('reason', ''))}"
    if kind == "ca_expired_alert":
        return f"<b>[🚨 永豐 CA 憑證已過期 · 無法下單]</b> {esc(ev.get('reason', ''))}"
    if kind == "late_fill_recovered":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[⚠️ 終態委託晚到成交已補入帳]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"補入 {esc(ev.get('delta_qty'))} 股（累計 {esc(ord_d.get('filled_quantity'))}/{esc(ord_d.get('quantity'))}）"
        )
    if kind == "cash_overdraft_alert":
        return f"<b>[🚨 {pool_zh}帳上現金透支警示]</b> {esc(ev.get('message', ''))}"
    if kind == "sell_overfill_alert":
        return f"<b>[🚨 賣出成交量超過帳上持股]</b> {esc(ev.get('message', ''))}"
    if kind == "bot_paused_rejections":
        return f"<b>[⚠️ 機器人連續拒單進入冷卻]</b> {esc(ev.get('bot_name'))}：{esc(ev.get('reason', ''))}"
    if kind == "bot_auto_recovered":
        return f"<b>[✅ 機器人已自動安全恢復]</b> {esc(ev.get('bot_name'))}：{esc(ev.get('reason', ''))}"
    if kind == "bot_eval_error":
        return f"<b>[⚠️ 單一機器人評估異常（已隔離保護其餘機器人）]</b> {esc(ev.get('bot_name'))}：{esc(ev.get('reason', ''))}"
    if kind == "bot_eval_recovered":
        return f"<b>[✅ 機器人評估已自動恢復正常]</b> {esc(ev.get('bot_name'))}：{esc(ev.get('reason', ''))}"
    if kind == "trailing_stop_unfilled_alert":
        return f"<b>[🚨 移動停利限價單久未成交]</b> {esc(ev.get('symbol'))}：{esc(ev.get('reason', ''))}"
    if kind == "quote_untradable_alert":
        sym = esc(ev.get("symbol"))
        shares = int(ev.get("held_shares") or 0)
        mins = int(ev.get("untradable_minutes") or 0)
        bname = esc(ev.get("bot_name") or sym)
        return (
            f"<b>[🚨 持股標的盤中報價持續不可交易]</b> {sym}（{bname}，持倉 {shares} 股，已持續 {mins} 分鐘）\n"
            f"說明：{esc(ev.get('reason', ''))}"
        )
    if kind == "reconcile_recovered":
        return f"<b>[✅ {'模擬帳本' if is_paper else '券商 API '}對帳已恢復一致]</b> {esc(ev.get('message', ''))}"
    if kind == "buy_blocked_insufficient_cash":
        sym_txt = f" {esc(ev.get('symbol'))}" if ev.get("symbol") else ""
        return (
            f"<b>[🛡️ 防違約買進攔截]{sym_txt}</b>\n"
            f"{esc(ev.get('reason', f'{pool_zh}可用{ccy_zh}不足，已阻擋買單防止違約'))}\n"
            "說明：賣出與停利不受影響，待資金到位或對帳恢復後將自動解除。"
        )
    if kind == "buy_cash_recovered":
        return f"<b>[✅ 買進資金安全閘門已自動恢復]</b> {esc(ev.get('reason', f'{pool_zh}可用{ccy_zh}已足夠，自動恢復買進功能'))}"
    if kind == "buy_cash_block_expired":
        return (
            f"<b>[ℹ️ 防違約買進攔截逾時結束]</b> "
            f"{esc(ev.get('reason', '先前攔截的買進需求已逾時且未再觸發（尚未重新確認帳戶餘額，下次買進前仍會執行防違約檢查）。'))}"
        )
    if kind == "order_price_corrected":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[成交均價明細校正]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"成交價由 {cur}{float(ev.get('old_price') or 0):.4f} 校正為 {cur}{float(ev.get('new_price') or 0):.4f}"
        )
    if kind == "order_tentative_finalized":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[跨日成交均價自動結案]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))}\n"
            f"說明：{esc(ev.get('reason', ''))}"
        )
    if kind == "order_rejected":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[⚠️ {broker_zh}拒單回報]</b> {esc(ord_d.get('symbol'))} {esc(ord_d.get('action'))} "
            f"{esc(ord_d.get('quantity'))} 股\n原因：{esc(ev.get('reason') or ev.get('message') or ord_d.get('note'))}"
        )
    if kind == "broker_unhealthy_alert":
        return f"<b>[🚨 {broker_zh}連線異常 · 暫停送單]</b> {esc(ev.get('message', ''))}"
    if kind == "broker_recovered_alert":
        return f"<b>[✅ {broker_zh}連線已恢復正常]</b> {esc(ev.get('message', ''))}"
    if kind == "cancel_failed_alert":
        ord_d = ev.get("order") or {}
        return (
            f"<b>[🚨 撤單多次失敗 · 請立即至{_broker_check_place(acct_id)}確認]</b> {esc(ord_d.get('symbol'))} "
            f"{esc(ord_d.get('action'))} {esc(ord_d.get('quantity'))} 股（單號 {esc(ord_d.get('broker_order_id') or ord_d.get('id'))}）\n"
            f"原因：{esc(ev.get('reason', ''))}"
        )
    if kind == "corrupt_row_quarantined":
        return (
            f"<b>[⚠️ 帳本異常列已自動隔離]</b> 補償佇列列 {esc(ev.get('row_id'))} "
            f"（{esc(ev.get('symbol'))}，原狀態 {esc(ev.get('old_status'))}）資料損毀已自動隔離並備份，"
            f"系統已繼續恢復與保護其餘機器人。"
        )
    if kind == "corrupt_bot_row_detected":
        return (
            f"<b>[🚨 機器人帳本異常列警示]</b> 機器人列 {esc(ev.get('bot_id'))} "
            f"（{esc(ev.get('symbol'))}，原狀態 {esc(ev.get('status'))}）JSON 資料無法解析；"
            f"為保護可能存在的真實持倉，系統<b>未覆寫或刪除該列</b>，已跳過並持續保護其餘健康機器人，請立即人工檢查資料庫！"
        )
    if kind == "corrupt_custom_etf_row_detected":
        return (
            f"<b>[🚨 自組 ETF 帳本異常列警示]</b> 自組 ETF 列 {esc(ev.get('etf_id'))} "
            f"（{esc(ev.get('ticker'))}）JSON 資料無法解析；為保護可能存在的真實成分股持倉，"
            f"系統<b>未覆寫或刪除該列</b>，且已略過以免阻塞其餘委託入帳，請立即人工檢查資料庫！"
        )
    if kind == "corrupt_manual_position_row_detected":
        return (
            f"<b>[🚨 手動現股持倉帳本異常列警示]</b> 手動現股列 {esc(ev.get('symbol'))} "
            f"JSON 資料無法解析；為保護可能存在的真實持倉，系統<b>未覆寫或刪除該列</b>，"
            f"已跳過以避免阻斷看板與對帳，請立即人工檢查資料庫！"
        )
    if kind == "custom_etf_traded":
        ticker = esc(ev.get("ticker"))
        act_map = {"BUY": "買進", "SELL": "賣出", "REBALANCE": "再平衡"}
        act_zh = act_map.get(str(ev.get("action") or "").upper(), str(ev.get("action") or ""))
        planned = int(ev.get("planned_count") or len(ev.get("legs") or []))
        filled = int(ev.get("filled_count") or 0)
        submitted = int(ev.get("submitted_count") or 0)
        unknown = int(ev.get("unknown_count") or 0)
        rejected = int(ev.get("rejected_count") or 0)
        skipped = int(ev.get("skipped_count") or 0)
        aborted = str(ev.get("aborted_reason") or "").strip()
        legs = ev.get("legs") or []
        leg_lines = []
        for lg in legs[:12]:
            st = str(lg.get("status") or "")
            p = lg.get("fill_price") or lg.get("limit_price") or 0
            leg_lines.append(
                f"• {esc(lg.get('symbol'))} {esc(lg.get('action'))} {esc(lg.get('quantity'))}股 @ {cur}{float(p):.2f} [{esc(st)}]"
            )
        if unknown > 0:
            head = f"<b>[⚠️ 自組 ETF {ticker} {esc(act_zh)} · 含狀態不明委託]</b>"
        elif aborted or skipped > 0:
            head = f"<b>[⚠️ 自組 ETF {ticker} {esc(act_zh)} · 籃子中途已中止]</b>"
        else:
            head = f"<b>[🏛️ 自組 ETF {ticker} {esc(act_zh)}]</b>"
        summary_line = (
            f"計畫 {planned}｜成交 {filled}｜已送出 {submitted}｜未送/略過 {skipped}｜不明 {unknown}｜拒單 {rejected}"
        )
        body_lines = [head, summary_line] + leg_lines
        if ev.get("message"):
            body_lines.append(esc(ev.get("message")))
        return "\n".join(body_lines)
    if kind == "compensation_partial_shortfall":
        sym = esc(ev.get("symbol"))
        act = str(ev.get("action") or "").upper()
        act_zh = "買進" if act == "BUY" else ("賣出" if act == "SELL" else act)
        planned = int(ev.get("planned_qty") or 0)
        sent = int(ev.get("sent_qty") or 0)
        shortfall = int(ev.get("shortfall_qty") or max(planned - sent, 0))
        rem_id = esc(ev.get("remainder_comp_id") or "")
        reason = esc(ev.get("reason") or "")
        return (
            f"<b>[⚠️ {mkt_zh}拆單補償部分送出：{sym} {act_zh}]</b>\n"
            f"原計畫 {planned:,} 股｜已送出 {sent:,} 股｜尚餘 {shortfall:,} 股已重排補償佇列"
            + (f" ({rem_id})" if rem_id else "")
            + (f"\n說明：{reason}" if reason else "")
        )
    if kind == "compensation_failed":
        item = ev.get("item") or {}
        sym = esc(ev.get("symbol") or item.get("symbol"))
        act = str(ev.get("action") or item.get("action") or "").upper()
        act_zh = "買進" if act == "BUY" else ("賣出" if act == "SELL" else act)
        qty = int(ev.get("quantity") or item.get("quantity") or 0)
        reason = esc(ev.get("reason") or item.get("resolution_note") or "未知原因")
        return (
            f"<b>[⚠️ 預約開盤補償單失敗：{sym} {act_zh} {qty:,} 股]</b>\n"
            f"原因：{reason}\n請至 App 確認是否需調整限價或重新下單。"
        )
    if kind in ("etf_bot_basket_sent", "etf_bot_basket_queued"):
        act_zh = "買進" if str(ev.get("action") or "").upper() == "BUY" else "賣出"
        queued = kind == "etf_bot_basket_queued"
        warn = "⚠️ " if (ev.get("unknown") or ev.get("partial_failure")) else ""
        status_zh = {
            "filled": "成交", "submitted": "已送出", "rejected": "券商拒單", "needs_review": "狀態不明",
            "cancelled": "已撤銷", "partially_filled": "部分成交", "cancel_pending": "撤單中",
            "unknown": "狀態不明", "pending_submit": "待確認", "expired": "已失效",
            "deferred": "暫緩", "skipped": "未送出",
        }
        lines = [f"<b>[{warn}自組 ETF 機器人{'整籃排隊' if queued else act_zh}]</b> {esc(ev.get('bot_name'))}（{esc(ev.get('ticker'))}）"]
        if queued:
            if not is_tw:
                when_zh = "美股開盤後重新檢核淨值再送單"
            elif act_zh == "賣出":
                when_zh = "08:30 起依今日參考價重新檢核淨值後掛出 ROD"
            else:
                when_zh = "09:00 開盤出現真實成交後重新檢核淨值再送單"
            lines.append(f"預計執行：{esc(ev.get('scheduled_open_tw'))}（{when_zh}）")
        if ev.get("message"):
            lines.append(f"說明：{esc(ev.get('message'))}")
        for lg in (ev.get("legs") or [])[:12]:
            px = float(lg.get("fill_price") or lg.get("limit_price") or 0)
            status = str(lg.get("status"))
            label = status_zh.get(status, "待確認")
            if status == "rejected" and (lg.get("retry_queued") or lg.get("queued")):
                label = "拒單待補"
            st = "" if queued else f" [{esc(label)}]"
            lines.append(f"• {esc(lg.get('symbol'))} {act_zh} {esc(lg.get('quantity'))} 股 @ {cur}{px:.2f}{st}")
        return "\n".join(lines)
    if kind == "custom_etf_queued":
        ticker = esc(ev.get("ticker"))
        act_map = {"BUY": "買進", "SELL": "賣出", "REBALANCE": "再平衡"}
        act_zh = act_map.get(str(ev.get("action") or "").upper(), str(ev.get("action") or ""))
        q_cnt = int(ev.get("queued_count") or len(ev.get("legs") or []))
        sched = esc(ev.get("scheduled_open_tw") or f"下次{mkt_zh}開盤")
        legs = ev.get("legs") or []
        leg_lines = [
            f"• {esc(lg.get('symbol'))} {esc(lg.get('action'))} {esc(lg.get('quantity'))}股（參考價 {cur}{float(lg.get('limit_price') or 0):.2f}）"
            for lg in legs[:12]
        ]
        head = f"<b>[🕒 自組 ETF {ticker} {esc(act_zh)} · 已排入開盤補償佇列（{q_cnt} 檔）]</b>"
        return "\n".join([head, f"預計執行：{sched}（{queued_exec_zh}，未成交每日續掛）"] + leg_lines)
    return None


async def send_telegram_message_detailed(
    settings: AppSettings,
    text: str,
    max_attempts: int = 3,
) -> tuple[bool, str, bool, float]:
    """Send Telegram HTML message with transient retry and structured backoff info.
    Returns `(ok, message, retryable, retry_after_sec)`:
    - R1-P3-4: `httpx.ReadTimeout` is NOT retried (server may already have delivered the alert).
    - R1-P2-7: Long `429 retry_after` (> 5s) returns `retryable=True` with full `retry_after_sec`
      so the caller's worker can schedule non-blocking requeue instead of burning retries & dropping alerts!
    """
    token = (settings.telegram_bot_token or "").strip()
    chat_id = (settings.telegram_chat_id or "").strip()
    if not token or not chat_id:
        return False, "尚未設定 Telegram Bot Token 或 Chat ID", False, 0.0

    url = f"https://api.telegram.org/bot{token}/sendMessage"
    payload = {
        "chat_id": chat_id,
        "text": text,
        "parse_mode": "HTML",
        "disable_web_page_preview": True,
    }
    timeout = httpx.Timeout(connect=3.0, read=6.0, write=3.0, pool=3.0)
    attempts = max(int(max_attempts), 1)
    last_err = "Telegram 發送失敗"
    last_retry_after = 0.0
    async with httpx.AsyncClient(timeout=timeout) as client:
        for attempt in range(attempts):
            try:
                resp = await client.post(url, json=payload)
                if resp.status_code == 200:
                    return True, "Telegram 通知發送成功", False, 0.0
                # Permanent client/config errors (400/401/403/404) should NEVER retry
                if resp.status_code in (400, 401, 403, 404):
                    err_msg = f"Telegram API 回傳 {resp.status_code}: {resp.text[:160]}"
                    logger.warning("Telegram permanent error: %s", err_msg)
                    return False, err_msg, False, 0.0
                last_err = f"Telegram API 回傳 {resp.status_code}: {resp.text[:160]}"
                retry_after = 0.0
                if resp.status_code == 429:
                    try:
                        retry_after = float((resp.json().get("parameters") or {}).get("retry_after") or 0)
                    except Exception:
                        retry_after = 0.0
                    if retry_after > 5.0:
                        logger.warning(
                            "Telegram rate-limited (retry_after=%.1fs); deferring to worker requeue",
                            retry_after,
                        )
                        return False, last_err, True, min(retry_after, 120.0)
                    last_retry_after = max(retry_after, 0.0)
                logger.warning(
                    "Telegram delivery transient failure (%d/%d): %s",
                    attempt + 1,
                    attempts,
                    last_err,
                )
                if attempt < attempts - 1:
                    wait_sec = retry_after if retry_after > 0 else (0.8 * (2 ** attempt))
                    await asyncio.sleep(min(wait_sec, 5.0))
            except httpx.ReadTimeout as exc:
                # R1-P3-4: Request already reached Telegram; avoid duplicate alert delivery on read timeout!
                err_msg = f"Telegram 讀取回應逾時（避免重複通知已中止重試）：{exc}"
                logger.warning("%s", err_msg)
                return False, err_msg, False, 0.0
            except Exception as exc:
                last_err = f"Telegram 發送異常：{exc}"
                logger.warning(
                    "Telegram delivery exception (%d/%d): %s",
                    attempt + 1,
                    attempts,
                    last_err,
                )
                if attempt < attempts - 1:
                    await asyncio.sleep(min(0.8 * (2 ** attempt), 3.0))
    return False, last_err, True, last_retry_after


async def send_telegram_message(
    settings: AppSettings,
    text: str,
    max_attempts: int = 3,
) -> tuple[bool, str]:
    ok, msg, _retryable, _retry_after = await send_telegram_message_detailed(
        settings, text, max_attempts=max_attempts
    )
    return ok, msg
