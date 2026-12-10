import { useCallback, useEffect, useRef, useState } from 'react'
import {
  ArrowDownToLine,
  FlaskConical,
  Pause,
  Play,
  RotateCcw,
  Save,
  Sliders,
  Trash2,
  TrendingDown,
  TrendingUp,
  X,
} from 'lucide-react'
import { useAppDialog } from './AppDialogProvider'
import { EtfBadge, EtfBasketLegs } from './EtfBasketLegs'
import { ClassicGridEditPanel } from './ClassicGridEditPanel'
import { ExtractGridProfitModal } from './ExtractGridProfitModal'
import {
  api,
  clearPendingOrderKey,
  getOrCreatePendingOrderKey,
  isAmbiguousOrderError,
  isDefiniteRejectionError,
  markPendingOrderUnknown,
} from '../api'
import type { BotItem, BrokerType, ColorScheme, KBar } from '../types'
import {
  accountCurrency,
  fmtBotPrice,
  fmtMoney,
  fmtPrice,
  fmtSignedMoney,
  fmtSignedPct,
  getMarketColors,
  isLiveAccount,
  isTwAccount,
} from '../utils/format'
import { accountShortLabel, nextExecutionFallback, orderCheckPlace } from '../utils/marketCopy'
import { corporateActionBadge, getCorporateActionResumeConfirm, getTogglePauseConfirm } from '../utils/botControls'
import { queueHintText } from '../utils/compStatus'
import { estimateTrancheRemainingCost } from '../utils/botInstrument'
import { isCustomEtfRequestable } from '../utils/liveCustomEtfs'
import { GridChart, type ClassicGridChartOverlay } from './GridChart'

/** Custom ETF bots: size of a manual basket order (omitted = next batch / sell everything) */
type BasketOrderSize = { sell_ratio_pct?: number; budget_usd?: number }

interface BotDetailModalProps {
  bot: BotItem
  accountId: BrokerType
  isPaperMode: boolean
  colorScheme: ColorScheme
  onClose: () => void
  onRefresh: () => Promise<void>
  onNotify: (msg: string) => void
}

export function BotDetailModal({
  bot,
  accountId,
  isPaperMode,
  colorScheme,
  onClose,
  onRefresh,
  onNotify,
}: BotDetailModalProps) {
  const dialog = useAppDialog()
  const colors = getMarketColors(colorScheme)
  const etfId = bot.custom_etf_id || null
  const [bars, setBars] = useState<KBar[]>([])
  const [loadingBars, setLoadingBars] = useState(true)
  const prevBarKeyRef = useRef<string>(`${accountId}:${bot.symbol}`)
  const [simPrice, setSimPrice] = useState<number>(bot.current_price ?? bot.avg_cost ?? 0)
  const [busy, setBusy] = useState(false)
  const actionInFlightRef = useRef(false)
  const [editing, setEditing] = useState(false)
  const [editBusy, setEditBusy] = useState(false)
  const [editPreviewOverlay, setEditPreviewOverlay] = useState<ClassicGridChartOverlay | null>(null)
  const [extractOpen, setExtractOpen] = useState(false)
  const isClassicGrid = bot.strategy_type === 'classic_grid' && Boolean(bot.classic_grid)
  const handleEditPreviewOverlay = useCallback((ov: ClassicGridChartOverlay | null) => {
    setEditPreviewOverlay(ov)
  }, [])

  // Editable parameter drafts
  const [tp1, setTp1] = useState(bot.tp1_pct)
  const [tp2, setTp2] = useState(bot.tp2_pct)
  const [trailPct, setTrailPct] = useState(bot.trailing_stop_pct)
  const [skimPct, setSkimPct] = useState(bot.skim_ratio_pct)

  // P2-15: Never clobber user parameter drafts while editing === true during 10s WS refreshes!
  useEffect(() => {
    setSimPrice(bot.current_price ?? bot.avg_cost ?? 0)
  }, [bot.id, bot.current_price, bot.avg_cost])

  useEffect(() => {
    if (!editing) {
      setEditPreviewOverlay(null)
      setTp1(bot.tp1_pct)
      setTp2(bot.tp2_pct)
      setTrailPct(bot.trailing_stop_pct)
      setSkimPct(bot.skim_ratio_pct)
    }
  }, [bot.id, bot.tp1_pct, bot.tp2_pct, bot.trailing_stop_pct, bot.skim_ratio_pct, editing])

  useEffect(() => {
    let alive = true
    const k = `${accountId}:${bot.symbol}`
    if (prevBarKeyRef.current !== k) {
      prevBarKeyRef.current = k
      setBars([])
      setLoadingBars(true)
    }
    if (etfId && !isCustomEtfRequestable(accountId, etfId)) {
      setLoadingBars(false)
      return
    }
    // The ticker of a Custom ETF has no market data of its own: its chart is the synthetic NAV
    const request: Promise<{ bars: KBar[] }> = etfId
      ? api.getCustomETFKbars(etfId, 120, accountId)
      : api.getKBars(bot.symbol, 120, accountId)
    request
      .then((res) => {
        if (alive) {
          setBars(res.bars)
          setLoadingBars(false)
        }
      })
      .catch(() => {
        if (alive) setLoadingBars(false)
      })
    return () => {
      alive = false
    }
  }, [bot.symbol, etfId, accountId])

  const applySimPrice = async (targetPrice: number | null, label: string) => {
    setBusy(true)
    try {
      const res = await api.simulatePrice(bot.symbol, targetPrice, accountId)
      await onRefresh()
      if (res.events && res.events.length > 0) {
        onNotify(`${label} → 已觸發策略事件（請見掛單或成交紀錄）`)
      } else {
        onNotify(label)
      }
    } catch (e) {
      onNotify(`模擬失敗：${(e as Error).message}`)
    } finally {
      setBusy(false)
    }
  }

  const ccy = accountCurrency(accountId)
  const priceText = (p: number) => fmtBotPrice(bot, p, ccy)
  const holdingText = etfId
    ? `${bot.symbol} 一籃子成分股（共 ${bot.total_shares} 股）`
    : `${bot.total_shares} 股 ${bot.symbol}`
  // Sorted like the ETF itself; constituents the ETF dropped (target 0%) go last
  const etfHoldings = [...(bot.etf_constituents || [])].sort(
    (a, b) => b.target_weight_pct - a.target_weight_pct
  )

  // Hold dates are exchange-local trading dates (inclusive)
  const exchangeToday = new Date().toLocaleDateString('en-CA', {
    timeZone: isTwAccount(accountId) ? 'Asia/Taipei' : 'America/New_York',
  })
  const holdActive = (d?: string | null) => Boolean(d && exchangeToday <= d)

  const handleEtfExtraBuy = async () => {
    const raw = await dialog.prompt({
      title: '加買一籃子',
      message: `請輸入要額外買進 ${bot.symbol} 的金額 (${ccy})，依目標權重分配到各成分股：`,
      inputMode: 'decimal',
      confirmText: '下一步',
    })
    if (raw === null) return
    const budget = Number(raw)
    if (!Number.isFinite(budget) || budget <= 0) {
      onNotify('金額必須大於 0')
      return
    }
    await handleManualOrder('BUY', { budget_usd: budget })
  }

  const handleManualOrder = async (action: 'BUY' | 'SELL', basket?: BasketOrderSize) => {
    if (busy || actionInFlightRef.current) return
    actionInFlightRef.current = true
    try {
      await _handleManualOrderInner(action, basket)
    } finally {
      actionInFlightRef.current = false
    }
  }

  const _handleManualOrderInner = async (action: 'BUY' | 'SELL', basket?: BasketOrderSize) => {
    const isTw = isTwAccount(accountId)
    // P2-13 & P2-16: Match backend's exact next waiting tranche + remaining shares in confirm prompt!
    const modeLbl =
      isLiveAccount(accountId)
        ? isTw
          ? '【🔴 永豐台股實盤 LIVE】'
          : '【🔴 永豐美股實盤 LIVE】'
        : isPaperMode
        ? '【模擬盤 Paper】'
        : `【${accountShortLabel(accountId)}】`
    const nextTranche = bot.tranches.find((t) => t.status === 'waiting')
    const remShares = nextTranche
      ? Math.max(nextTranche.planned_shares - nextTranche.filled_shares, 1)
      : null
    const priceTxt =
      bot.current_price != null ? fmtPrice(bot.current_price, ccy) : '無即時報價'
    const sellPct = basket?.sell_ratio_pct
    const etfBuyLegs = (nextTranche?.etf_legs || [])
      .filter((l) => l.planned_shares > l.filled_shares)
      .map((l) => `${l.symbol} ${l.planned_shares - l.filled_shares} 股`)
      .join('、')
    const detail = etfId
      ? action === 'BUY'
        ? basket?.budget_usd
          ? `額外買進 ${bot.symbol} 一籃子，金額 ${fmtMoney(basket.budget_usd, ccy)}`
          : nextTranche
          ? `立即買進第 ${nextTranche.index} 批，約 ${fmtMoney(
              estimateTrancheRemainingCost(nextTranche, bot.current_price ?? 0, true),
              ccy
            )}${etfBuyLegs ? `\n成分股：${etfBuyLegs}` : ''}`
          : '買進下一批（目前無待買批次）'
        : sellPct
        ? `賣出 ${bot.symbol} 持倉約 ${sellPct}%（約 ${fmtMoney(
            (bot.market_value_usd * sellPct) / 100,
            ccy
          )}），並讓剩餘持倉回到目標權重`
        : `全部賣出 ${holdingText}，市值約 ${fmtMoney(
            bot.market_value_usd,
            ccy
          )}\n送出後機器人會同時「停止加碼」，避免一邊出場一邊自動買回；想再次進場時按「恢復加碼」`
      : action === 'BUY'
        ? `買進下一批 ${bot.symbol}（${
            nextTranche ? `第 ${nextTranche.index} 批剩餘 ${remShares} 股` : '無待買待機批次'
          } @ 現價 ${priceTxt}）`
        : `全部賣出 ${bot.symbol} ${bot.total_shares} 股 @ 現價 ${priceTxt}\n送出後機器人會同時「停止加碼」，避免一邊出場一邊自動買回；想再次進場時按「恢復加碼」`
    const okManual = await dialog.confirm({
      title: `${modeLbl} 確認手動下單`,
      message: `機器人：${bot.name}\n動作：${detail}\n\n確定送出委託？`,
      confirmText: '確認送出委託',
      tone: isLiveAccount(accountId) ? 'danger' : 'warning',
    })
    if (!okManual) {
      return
    }
    const sig = `${accountId}:${bot.id}:${action}:${bot.total_shares}${
      basket ? `:${JSON.stringify(basket)}` : ''
    }`
    const summaryLabel = `${bot.symbol} ${action === 'BUY' ? '手動加碼' : '手動賣出'}`
    const idemKey = getOrCreatePendingOrderKey('manual_bot', accountId, sig, 'man', summaryLabel)
    setBusy(true)
    try {
      const res = await api.manualOrder(bot.id, action, undefined, accountId, idemKey, basket)
      const ordStatus = res.order?.status
      const isUnknown =
        Boolean(res.unknown) ||
        res.event === 'order_unknown' ||
        ordStatus === 'unknown' ||
        ordStatus === 'needs_review'
      if (isUnknown) {
        markPendingOrderUnknown(
          'manual_bot',
          accountId,
          sig,
          summaryLabel,
          String(res.message || `委託結果不明，請檢查${orderCheckPlace(accountId)}`),
          idemKey
        )
        await onRefresh()
        onNotify(`⚠️ ${String(res.message || `${bot.symbol} 委託結果不明，請先檢查${orderCheckPlace(accountId)}，切勿重複送單！`)}`)
      } else {
        clearPendingOrderKey('manual_bot', accountId, sig)
        await onRefresh()
        const queuedRes = res as typeof res & {
          queued?: boolean
          compensation?: { scheduled_open_tw?: string; wait_code?: string | null; resolution_note?: string }
        }
        // P2-05: Classic Grid manual exit uses its native exit state machine (never WideGrid 30-day comp copy).
        if (
          res.event === 'classic_grid_exit_armed' ||
          res.event === 'classic_grid_manual_exit' ||
          (isClassicGrid && res.message)
        ) {
          onNotify(String(res.message || `已送出 ${bot.symbol} 普通網格清倉指令`))
        } else if (queuedRes.queued) {
          const comp = queuedRes.compensation
          // Red-team P2-21: the backend's own reason / wait code first (never a hardcoded open time)
          onNotify(
            comp?.wait_code === 't1_locked'
              ? `${bot.symbol} 今日買進股數需待次一交易日 08:30 起賣出，已排入 ${comp?.scheduled_open_tw || '次一交易日 08:30'} 出場（未成交每日續掛，最長 30 個交易日）`
              : `${bot.symbol} 已排隊：${queueHintText(comp, nextExecutionFallback(isTwAccount(accountId) ? 'TW' : 'US'), isTwAccount(accountId) ? 'TW' : 'US')}（未成交每日續掛，最長 30 個交易日）`
          )
        } else if (res.etf_basket) {
          onNotify(
            `${res.partial_failure ? '⚠️ ' : ''}${
              res.message || `已送出 ${bot.symbol} ${res.legs?.length ?? 0} 檔成分股委託，請檢查歷史委託`
            }`
          )
        } else if (res.partial_failure) {
          onNotify(
            `⚠️ ${String(
              res.message ||
                `${bot.symbol} ${isTwAccount(accountId) ? '台股拆單部分送出' : '委託部分送出'}（預計 ${res.requested_quantity ?? '—'} 股，已送 ${res.sent_quantity ?? '—'} 股，未送 ${res.failed_quantity ?? '—'} 股），請至歷史委託核對`
            )}`
          )
        } else if (ordStatus === 'filled') {
          onNotify(action === 'BUY' ? `${bot.symbol} 手動加碼已成交` : `${bot.symbol} 手動賣出已成交`)
        } else if (ordStatus === 'submitted' || ordStatus === 'partially_filled') {
          onNotify(action === 'BUY' ? `已送出 ${bot.symbol} 手動加碼委託（等待成交）` : `已送出 ${bot.symbol} 手動賣出委託（等待成交）`)
        } else {
          onNotify(`已送出 ${bot.symbol} 手動委託請求（狀態：${ordStatus || '待確認'}），請檢查歷史委託`)
        }
      }
    } catch (e) {
      if (isDefiniteRejectionError(e)) {
        clearPendingOrderKey('manual_bot', accountId, sig)
        onNotify(`下單失敗：${(e as Error).message}`)
      } else {
        markPendingOrderUnknown('manual_bot', accountId, sig, summaryLabel, (e as Error).message, idemKey)
        onNotify(
          isAmbiguousOrderError(e)
            ? `⚠️ ${(e as Error).message}`
            : `⚠️ 委託結果不明（${(e as Error).message}），請檢查${orderCheckPlace(accountId)}，切勿重複送單`
        )
      }
    } finally {
      setBusy(false)
    }
  }

  const handleToggleBuys = async () => {
    const nextBuyPaused = !bot.buy_paused
    if (!nextBuyPaused) {
      const ca = getCorporateActionResumeConfirm(bot, 'buys', isPaperMode)
      if (ca && !(await dialog.confirm(ca))) return
    }
    if (!nextBuyPaused && bot.status !== 'paused') {
      const opts = getTogglePauseConfirm({ ...bot, buy_paused: false }, false, ccy, isPaperMode)
      if (opts && !(await dialog.confirm({ ...opts, title: '恢復加碼後將立即買進' }))) return
    }
    setBusy(true)
    try {
      await api.updateBot(bot.id, { buy_paused: nextBuyPaused }, accountId)
      await onRefresh()
      onNotify(
        nextBuyPaused
          ? `${bot.symbol} 已停止加碼並撤銷買單，停利與移動停利持續運作`
          : `${bot.symbol} 已恢復自動加碼`
      )
    } catch (e) {
      onNotify(`切換失敗：${(e as Error).message}`)
    } finally {
      setBusy(false)
    }
  }

  const handleTogglePause = async (explicitPaused?: boolean) => {
    const targetPaused =
      explicitPaused !== undefined ? explicitPaused : bot.status !== 'paused'
    if (targetPaused !== (bot.status === 'paused')) {
      const opts = getTogglePauseConfirm(bot, targetPaused, ccy, isPaperMode)
      if (opts && !(await dialog.confirm(opts))) return
    }
    setBusy(true)
    try {
      await api.toggleBot(bot.id, accountId, targetPaused)
      await onRefresh()
      if (targetPaused && bot.pause_reason === 'auto_reject_cooldown') {
        onNotify('已將冷卻暫停改為永久手動暫停（不會自動恢復）')
      }
    } catch (e) {
      onNotify(`狀態切換失敗：${(e as Error).message}`)
    } finally {
      setBusy(false)
    }
  }

  const handleSaveParams = async () => {
    setBusy(true)
    try {
      await api.updateBot(
        bot.id,
        {
          tp1_pct: tp1,
          tp2_pct: tp2,
          trailing_stop_pct: trailPct,
          skim_ratio_pct: skimPct,
        },
        accountId
      )
      await onRefresh()
      setEditing(false)
      onNotify('機器人策略參數已更新')
    } catch (e) {
      onNotify(`儲存參數失敗：${(e as Error).message}`)
    } finally {
      setBusy(false)
    }
  }

  const handleDelete = async () => {
    if (busy || actionInFlightRef.current) return
    actionInFlightRef.current = true
    try {
      await _handleDeleteInner()
    } finally {
      actionInFlightRef.current = false
    }
  }

  const _handleDeleteInner = async () => {
    let transfer = false
    if (bot.total_shares > 0) {
      const okDelTransfer = await dialog.confirm({
        title: '刪除機器人並轉移持股',
        message: `機器人「${bot.name}」目前尚持有 ${holdingText}！\n按「確認刪除並轉移」將先把這 ${bot.total_shares} 股轉移至「手動現股持倉」保存成本並刪除機器人；按「取消」則保留機器人。`,
        confirmText: '確認刪除並轉移',
        tone: 'danger',
      })
      if (!okDelTransfer) {
        return
      }
      transfer = true
    } else {
      const okDel = await dialog.confirm({
        title: '刪除機器人',
        message: `確定要刪除機器人「${bot.name}」嗎？（會先確認撤銷在途掛單，歷史紀錄保留）`,
        confirmText: '確認刪除',
        tone: 'danger',
      })
      if (!okDel) {
        return
      }
    }
    setBusy(true)
    try {
      await api.deleteBot(bot.id, transfer, accountId)
      await onRefresh()
      onClose()
      onNotify(
        transfer
          ? `已將 ${holdingText} 轉入手動持倉並刪除機器人 ${bot.name}`
          : `已刪除機器人 ${bot.name}`
      )
    } catch (e) {
      onNotify(`刪除失敗：${(e as Error).message}`)
    } finally {
      setBusy(false)
    }
  }

  const baseAnchor = bot.avg_cost > 0 ? bot.avg_cost : (bot.current_price ?? 100)
  const sliderMin = Math.max(1, Math.round(baseAnchor * 0.65))
  const sliderMax = Math.round(baseAnchor * 1.55)

  return (
    <div
      className="fixed inset-0 z-50 flex items-end justify-center bg-black/75 backdrop-blur-sm sm:items-center sm:p-4"
      onClick={() => {
        if (!busy && !editBusy) onClose()
      }}
    >
      <div
        className="max-h-[92vh] w-full max-w-4xl overflow-y-auto rounded-t-3xl border border-slate-800 bg-[#111622] shadow-2xl sm:rounded-2xl"
        onClick={(e) => e.stopPropagation()}
      >
        {/* Sticky Modal Header */}
        <div className="sticky top-0 z-10 flex items-center justify-between border-b border-slate-800 bg-[#111622]/95 px-4 py-3.5 backdrop-blur sm:px-5">
          <div>
            <div className={etfId ? 'flex flex-wrap items-center gap-2' : 'flex items-center gap-2'}>
              <span className="font-mono-num text-lg font-bold text-white">{bot.symbol}</span>
              {etfId && <EtfBadge />}
              <span className="text-sm font-medium text-slate-300">{bot.name}</span>
              {isClassicGrid && bot.classic_grid ? (
                <>
                  <span className="rounded-md bg-emerald-500/20 px-2 py-0.5 text-[11px] font-semibold text-emerald-300">
                    普通網格
                  </span>
                  <span className="rounded-md bg-slate-800 px-2 py-0.5 text-[11px] text-slate-300">
                    已套利 {bot.classic_grid.completed_arbitrage_count} 次
                  </span>
                  {bot.pause_reason === 'classic_grid_edit_wait_cancel' && (
                    <span className="rounded-md bg-amber-500/20 px-2 py-0.5 text-[11px] font-semibold text-amber-300">
                      待撤單套用修改
                    </span>
                  )}
                  {bot.classic_grid.exit_active && (
                    <span className="rounded-md bg-rose-500/20 px-2 py-0.5 text-[11px] font-semibold text-rose-300">
                      清倉出場中
                    </span>
                  )}
                </>
              ) : (
                <span className="rounded-md bg-slate-800 px-2 py-0.5 text-[11px] text-slate-400">
                  第 {bot.cycle_count} 輪
                </span>
              )}
              {bot.buy_paused && (
                <span className="rounded-md bg-amber-500/20 px-2 py-0.5 text-[11px] font-semibold text-amber-300">
                  {isClassicGrid ? '已停止低買' : '已停止加碼'}
                </span>
              )}
              {(() => {
                const ca = corporateActionBadge(bot)
                return ca ? (
                  <span
                    title={bot.corporate_action_note || ca.label}
                    className={`rounded-md px-2 py-0.5 text-[11px] font-semibold ${
                      ca.tone === 'danger' ? 'bg-[#F23645]/20 text-[#FF8A93]' : 'bg-amber-500/20 text-amber-300'
                    }`}
                  >
                    {ca.label}
                  </span>
                ) : null
              })()}
              {etfId && bot.nav_verified === false && (
                <span
                  title={bot.nav_unverified_reason || '淨值尚未通過報價驗證'}
                  className="rounded-md bg-amber-500/20 px-2 py-0.5 text-[11px] font-semibold text-amber-300"
                >
                  淨值未驗證
                </span>
              )}
              {(bot.etf_gap_count ?? 0) > 0 && (
                <span className="rounded-md bg-amber-500/20 px-2 py-0.5 text-[11px] font-semibold text-amber-300">
                  缺口補單 {bot.etf_gap_count} 檔
                </span>
              )}
            </div>
            <div className="mt-0.5 flex flex-wrap items-center gap-3 font-mono-num text-xs">
              <span className="text-white">
                現價 {bot.current_price != null ? priceText(bot.current_price) : '—'}
              </span>
              <span className={bot.change_pct != null ? colors.pnlText(bot.change_pct) : 'text-amber-300'}>
                {bot.change_pct != null ? fmtSignedPct(bot.change_pct) : '無即時報價'}
              </span>
              {bot.avg_cost > 0 && (
                <span className="text-sky-300">
                  均價 {priceText(bot.avg_cost)}（{bot.total_shares} 股 ·{' '}
                  {etfId && `市值 ${fmtMoney(bot.market_value_usd, ccy)} · `}
                  <strong className={colors.pnlText(bot.unrealized_pnl_usd)}>
                    {fmtSignedMoney(bot.unrealized_pnl_usd, accountCurrency(accountId))} / {fmtSignedPct(bot.unrealized_pnl_pct)}
                  </strong>
                  ）
                </span>
              )}
            </div>
          </div>
          <button
            type="button"
            disabled={busy || editBusy}
            onClick={onClose}
            className="rounded-xl p-2 text-slate-400 hover:bg-slate-800 hover:text-white disabled:cursor-not-allowed disabled:opacity-40"
          >
            <X className="h-5 w-5" />
          </button>
        </div>

        <div className="space-y-4 p-4 sm:p-5">
          {/* Interactive TradingView Candlestick Chart with Grid Overlay (P2-06: livePrice stitched in-place) */}
          <GridChart
            bars={bars}
            livePrice={bot.current_price ?? null}
            liveStitchDate={
              isPaperMode
                ? null
                : new Intl.DateTimeFormat('en-CA', {
                    timeZone: isTwAccount(accountId) ? 'Asia/Taipei' : 'America/New_York',
                  }).format(new Date())
            }
            loading={loadingBars}
            colorScheme={colorScheme}
            tranches={isClassicGrid ? [] : bot.tranches}
            tpTiers={isClassicGrid ? [] : bot.tp_tiers}
            classicGridOverlay={
              isClassicGrid && bot.classic_grid && bot.classic_grid.grid_prices.length >= 2
                ? editPreviewOverlay ?? {
                    gridPrices: bot.classic_grid.grid_prices,
                    currentPrice: bot.current_price ?? bot.avg_cost ?? bot.classic_grid.grid_prices[0],
                    perGridShares: bot.classic_grid.per_grid_shares,
                    isPreview: false,
                    takeProfit: bot.classic_grid.take_profit_price ?? null,
                    stopLoss: bot.classic_grid.stop_loss_price ?? null,
                    triggerPrice: bot.classic_grid.trigger_price ?? null,
                  }
                : null
            }
            drawingScopeKey={!etfId ? `${isTwAccount(accountId) ? 'TW' : 'US'}:${bot.symbol}` : null}
            avgCost={bot.avg_cost}
            height={280}
          />

          {/* Classic Grid Summary & Profit Extraction Bar */}
          {bot.strategy_type === 'classic_grid' && bot.classic_grid && (
            <div className="rounded-2xl border border-emerald-500/30 bg-[#0E131D] p-3.5 text-xs">
              <div className="flex flex-wrap items-center justify-between gap-2">
                <div className="space-y-0.5 font-mono-num">
                  <div className="font-bold text-white">
                    普通網格：{fmtPrice(bot.classic_grid.lower_price, ccy)} ~ {fmtPrice(bot.classic_grid.upper_price, ccy)}（{bot.classic_grid.grid_count} 格 · {bot.classic_grid.grid_mode === 'geometric' ? '等比' : '等差'}）
                  </div>
                  <div className="text-[11px] text-slate-400">
                    已完成套利 {bot.classic_grid.completed_arbitrage_count} 次 · 累積套利{' '}
                    <span className="text-emerald-400">{fmtMoney(bot.classic_grid.realized_grid_profit_usd, ccy)}</span> · 已提取{' '}
                    <span className="text-slate-200">{fmtMoney(bot.classic_grid.extracted_profit_usd, ccy)}</span> · 可提取{' '}
                    <span className="font-bold text-[#F96A24]">
                      {fmtMoney(
                        bot.classic_grid.withdrawable_grid_profit_usd ??
                          Math.max(0, bot.classic_grid.realized_grid_profit_usd - bot.classic_grid.extracted_profit_usd),
                        ccy
                      )}
                    </span>
                  </div>
                </div>
                <button
                  type="button"
                  onClick={() => setExtractOpen(true)}
                  className="inline-flex items-center gap-1.5 rounded-xl bg-emerald-500 px-3 py-1.5 text-xs font-bold text-slate-950 hover:bg-emerald-400"
                >
                  <ArrowDownToLine className="h-3.5 w-3.5" /> 提取網格套利資金
                </button>
              </div>
            </div>
          )}

          {/* Paper Mode Interactive Price Simulator */}
          {isPaperMode && (
            <div className="rounded-2xl border border-purple-500/35 bg-purple-500/8 p-3.5">
              <div className="flex flex-wrap items-center justify-between gap-2">
                <div className="flex items-center gap-2 text-xs font-semibold text-purple-300">
                  <FlaskConical className="h-4 w-4" />
                  {etfId
                    ? '模擬淨值沙盒（同步縮放所有成分股價格，測試觸價買進與停利再平衡）'
                    : isClassicGrid
                    ? '模擬盤價位沙盒（拉動測試普通網格低買高賣套利、觸發價、移動網格與自動止盈止損）'
                    : '模擬盤價位沙盒（拉動測試觸價買進、階梯停利與移動停利抽水）'}
                </div>
                {(bot.is_simulated_override || etfId) && (
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => applySimPrice(null, `已恢復 ${bot.symbol} 實際市場報價`)}
                    className="inline-flex items-center gap-1 rounded-lg border border-purple-400/40 bg-purple-500/20 px-2.5 py-1 text-[11px] font-medium text-purple-200 hover:bg-purple-500/30"
                  >
                    <RotateCcw className="h-3 w-3" /> 恢復真實市價
                  </button>
                )}
              </div>

              <div className="mt-3 flex flex-col gap-3 sm:flex-row sm:items-center">
                <input
                  type="range"
                  min={sliderMin}
                  max={sliderMax}
                  step={0.5}
                  value={Math.min(sliderMax, Math.max(sliderMin, simPrice))}
                  onChange={(e) => setSimPrice(Number(e.target.value))}
                  className="grid-slider flex-1"
                />
                <div className="flex items-center gap-2">
                  <input
                    type="number"
                    step="0.5"
                    value={simPrice}
                    onChange={(e) => setSimPrice(Number(e.target.value) || 0)}
                    className="w-24 rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-xs text-white"
                  />
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => applySimPrice(simPrice, `模擬 ${bot.symbol} ${etfId ? '淨值' : '市價'}跳至 ${priceText(simPrice)}`)}
                    className="rounded-lg bg-purple-500 px-3 py-1.5 text-xs font-bold text-white hover:bg-purple-400 disabled:opacity-50"
                  >
                    套用模擬價
                  </button>
                </div>
              </div>

              <div className="mt-2.5 flex flex-wrap gap-1.5">
                {(etfId
                  ? [
                      { label: '淨值 -10%', factor: 0.9 },
                      { label: '淨值 -20%', factor: 0.8 },
                      { label: '淨值 +20%', factor: 1.2 },
                      { label: '淨值 +35%', factor: 1.35 },
                    ]
                  : isClassicGrid
                  ? [
                      { label: '模擬下探 -8%', factor: 0.92 },
                      { label: '模擬回檔 -4%', factor: 0.96 },
                      { label: '模擬反彈 +4%', factor: 1.04 },
                      { label: '模擬上攻 +8%', factor: 1.08 },
                    ]
                  : [
                      { label: '模擬續跌 -12%', factor: 0.88 },
                      { label: '模擬恐慌 -22%', factor: 0.78 },
                      { label: '模擬反彈 +20%', factor: 1.2 },
                      { label: '模擬大漲 +35%', factor: 1.35 },
                      { label: '模擬衝高 +48%', factor: 1.48 },
                    ]
                ).map((sc) => {
                  const target = Math.round(baseAnchor * sc.factor * 100) / 100
                  return (
                    <button
                      key={sc.label}
                      type="button"
                      disabled={busy}
                      onClick={() => {
                        setSimPrice(target)
                        applySimPrice(target, `${sc.label} (${priceText(target)})`)
                      }}
                      className="rounded-lg border border-purple-500/30 bg-[#0E131D] px-2.5 py-1 text-[11px] text-purple-200 transition hover:bg-purple-500/20"
                    >
                      {sc.label} ({etfId ? target.toFixed(1) : fmtMoney(target, ccy, 0)})
                    </button>
                  )
                })}
                {bot.trailing_armed && bot.trailing_high_price > 0 && (
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => {
                      const stopP = Math.round(bot.trailing_high_price * (1 - (bot.trailing_stop_pct + 1) / 100) * 100) / 100
                      setSimPrice(stopP)
                      applySimPrice(stopP, `觸發移動停利回落 (${priceText(stopP)})`)
                    }}
                    className="rounded-lg border border-amber-500/40 bg-amber-500/15 px-2.5 py-1 text-[11px] font-semibold text-amber-300 hover:bg-amber-500/25"
                  >
                    模擬跌破移動停利線
                  </button>
                )}
              </div>
            </div>
          )}

          {/* Strategy-Specific Breakdown: Classic Spot Grid vs Wide-Grid / Core DCA */}
          {isClassicGrid && bot.classic_grid ? (
            <div className="space-y-3.5" data-testid="classic-grid-detail-section">
              {/* Classic Grid Parameters & Risk Overview */}
              <div className="rounded-2xl border border-slate-800 bg-[#0E131D] p-3.5 text-xs">
                <div className="mb-2.5 flex flex-wrap items-center justify-between gap-2">
                  <h3 className="font-semibold text-emerald-400">普通網格運作規格與風控參數</h3>
                  <span className="font-mono-num text-[11px] text-slate-400">
                    總投資額 {fmtMoney(bot.budget_usd, ccy, 0)} · 每格 {bot.classic_grid.per_grid_shares.toLocaleString()} 股
                  </span>
                </div>
                <div className="grid grid-cols-2 gap-2.5 font-mono-num sm:grid-cols-4">
                  <div className="rounded-xl bg-[#131822] px-3 py-2">
                    <div className="text-[10px] text-slate-400">價格區間 / 模式</div>
                    <div className="mt-0.5 font-bold text-white">
                      {fmtPrice(bot.classic_grid.lower_price, ccy)} ~ {fmtPrice(bot.classic_grid.upper_price, ccy)}
                    </div>
                    <div className="text-[10px] text-slate-400">
                      {bot.classic_grid.grid_count} 格 · {bot.classic_grid.grid_mode === 'geometric' ? '等比間隔' : '等差間隔'}
                    </div>
                  </div>
                  <div className="rounded-xl bg-[#131822] px-3 py-2">
                    <div className="text-[10px] text-slate-400">滑價上限 / 移動網格</div>
                    <div className="mt-0.5 font-bold text-white">{bot.slippage_limit_pct}%</div>
                    <div className="text-[10px] text-slate-400">
                      移動網格：
                      {bot.classic_grid.trailing_up_enabled
                        ? `已開啟${
                            bot.classic_grid.trailing_up_cap_price
                              ? `（上限 ${fmtPrice(bot.classic_grid.trailing_up_cap_price, ccy)}）`
                              : ''
                          }${
                            (bot.classic_grid.trailing_up_count ?? 0) > 0
                              ? ` · 已上移 ${bot.classic_grid.trailing_up_count} 次`
                              : ''
                          }`
                        : '未開啟'}
                    </div>
                  </div>
                  <div className="rounded-xl bg-[#131822] px-3 py-2">
                    <div className="text-[10px] text-slate-400">啟動觸發價</div>
                    <div className="mt-0.5 font-bold text-white">
                      {bot.classic_grid.trigger_price ? fmtPrice(bot.classic_grid.trigger_price, ccy) : '立即啟動'}
                    </div>
                    <div className="text-[10px] text-slate-400">
                      {bot.classic_grid.trigger_activated ? '已觸發運作中' : '等待觸價啟動'}
                    </div>
                  </div>
                  <div className="rounded-xl bg-[#131822] px-3 py-2">
                    <div className="text-[10px] text-slate-400">自動止盈 / 止損</div>
                    <div className="mt-0.5 font-bold text-emerald-300">
                      止盈：{bot.classic_grid.take_profit_price ? fmtPrice(bot.classic_grid.take_profit_price, ccy) : '未設定'}
                    </div>
                    <div className="text-[10px] text-rose-300">
                      止損：{bot.classic_grid.stop_loss_price ? fmtPrice(bot.classic_grid.stop_loss_price, ccy) : '未設定'}
                    </div>
                  </div>
                </div>
              </div>

              {/* Per-Level Classic Grid Table (High to Low like Pionex Order Grid) */}
              <div className="rounded-2xl border border-slate-800 bg-[#0E131D] p-3.5 text-xs">
                <div className="mb-2.5 flex flex-wrap items-center justify-between gap-2">
                  <h3 className="font-semibold text-white">
                    網格格位掛單與持倉明細（共 {bot.classic_grid.levels.length} 格 · 持倉{' '}
                    {bot.classic_grid.levels.filter((lv) => lv.holding_shares > 0).length} 格）
                  </h3>
                  <span className="text-[11px] text-slate-400">
                    每側動態維護最近 3 格實掛單，其餘待機防卡資金
                  </span>
                </div>
                <div className="max-h-64 overflow-y-auto overflow-x-auto">
                  <table className="w-full min-w-[520px] text-left font-mono-num text-[11px]">
                    <thead className="sticky top-0 bg-[#0E131D]">
                      <tr className="border-b border-slate-800 text-[10px] text-slate-400">
                        <th className="pb-1.5 font-normal">格位</th>
                        <th className="pb-1.5 text-right font-normal">低買價</th>
                        <th className="pb-1.5 text-right font-normal">高賣價</th>
                        <th className="pb-1.5 text-center font-normal">狀態</th>
                        <th className="pb-1.5 text-right font-normal">持股 / 進場均價</th>
                        <th className="pb-1.5 text-right font-normal">套利次數</th>
                      </tr>
                    </thead>
                    <tbody className="divide-y divide-slate-800/60">
                      {[...bot.classic_grid.levels]
                        .sort((a, b) => b.index - a.index)
                        .map((lv) => {
                          const hasSellOrder = Boolean(lv.active_sell_order_id)
                          const hasBuyOrder = Boolean(lv.active_buy_order_id)
                          const isHeld = lv.holding_shares > 0
                          const statusBadge = hasSellOrder
                            ? { label: '掛賣中', cls: 'bg-[#F23645]/20 text-[#FF8A93]' }
                            : hasBuyOrder
                            ? { label: '掛買中', cls: 'bg-[#00B578]/20 text-[#00B578]' }
                            : isHeld
                            ? { label: '持倉待機賣', cls: 'bg-sky-500/20 text-sky-300' }
                            : { label: '待機低買', cls: 'bg-slate-800 text-slate-400' }
                          return (
                            <tr key={lv.index} className="hover:bg-[#131822]">
                              <td className="py-1.5 font-semibold text-slate-200">#{lv.index + 1}</td>
                              <td className="py-1.5 text-right text-[#00B578]">{fmtPrice(lv.buy_price, ccy)}</td>
                              <td className="py-1.5 text-right text-[#F23645]">{fmtPrice(lv.sell_price, ccy)}</td>
                              <td className="py-1.5 text-center">
                                <span className={`rounded px-1.5 py-0.5 text-[10px] font-semibold ${statusBadge.cls}`}>
                                  {statusBadge.label}
                                </span>
                              </td>
                              <td className="py-1.5 text-right text-slate-200">
                                {isHeld
                                  ? `${lv.holding_shares.toLocaleString()} 股 · ${fmtPrice(lv.entry_price, ccy)}`
                                  : '—'}
                              </td>
                              <td className="py-1.5 text-right text-amber-300">
                                {lv.completed_cycles > 0 ? `${lv.completed_cycles} 次` : '0'}
                              </td>
                            </tr>
                          )
                        })}
                    </tbody>
                  </table>
                </div>
              </div>
            </div>
          ) : (
            /* Two-Column Breakdown: Buy Tranches & Take-Profit Tiers (WideGrid / CoreDCA only) */
            <div className="grid grid-cols-1 gap-3.5 md:grid-cols-2">
            {/* Buy Tranches */}
            <div className="rounded-2xl border border-slate-800 bg-[#0E131D] p-3.5">
              <div className="mb-2.5 flex items-center justify-between">
                <h3 className="flex items-center gap-1.5 text-xs font-semibold text-emerald-400">
                  <TrendingDown className="h-4 w-4" /> 倒金字塔分段買進（{bot.anchor_mode === 'deep_dip' ? '深跌階梯' : '波段高點'}）
                </h3>
                <span className="font-mono-num text-[11px] text-slate-400">
                  基準高點 {priceText(bot.reference_high)}
                </span>
              </div>
              <div className="space-y-2">
                {bot.tranches.map((tr) => (
                  <div
                    key={tr.index}
                    className="rounded-xl border border-slate-800/80 bg-[#131822] px-3 py-2 text-xs"
                  >
                    <div className="flex items-center justify-between">
                      <div>
                        <div className="font-medium text-slate-200">
                          第 {tr.index} 批（{tr.weight_pct}% · {tr.drop_pct === 0 ? '首建倉' : `-${tr.drop_pct}%`}）
                        </div>
                        <div className="font-mono-num text-[11px] text-slate-400">
                          預算 {fmtMoney(tr.allocated_usd, accountCurrency(accountId), 0)} ·{' '}
                          {etfId && tr.filled_shares > 0 && tr.filled_shares < tr.planned_shares
                            ? `${tr.filled_shares}/${tr.planned_shares}`
                            : tr.filled_shares || tr.planned_shares}{' '}
                          股
                        </div>
                      </div>
                      <div className="text-right">
                        <div className="font-mono-num font-bold text-white">
                          {priceText(tr.fill_price ?? tr.trigger_price)}
                        </div>
                        <span
                          className={`text-[10px] font-medium ${
                            tr.status === 'filled'
                              ? 'text-sky-400'
                              : tr.status === 'staged'
                              ? 'text-emerald-400'
                              : tr.status === 'submitted'
                              ? 'text-amber-300'
                              : tr.status === 'cancel_pending'
                              ? 'text-purple-300'
                              : tr.status === 'unknown'
                              ? 'text-rose-400'
                              : bot.disposition_buy_hold
                              ? 'text-orange-300'
                              : 'text-slate-500'
                          }`}
                        >
                          {tr.status === 'filled'
                            ? '已成交'
                            : tr.status === 'staged'
                            ? '逼近預掛中'
                            : tr.status === 'submitted'
                            ? (isPaperMode ? '模擬委託中' : '券商委託中')
                            : tr.status === 'cancel_pending'
                            ? '撤單確認中'
                            : tr.status === 'unknown'
                            ? '狀態不明(待查)'
                            : tr.status === 'skipped'
                            ? '已略過'
                            : bot.buy_paused
                            ? '已停止加碼'
                            : bot.disposition_buy_hold
                            ? '處置股暫停買進 · 解除後自動恢復'
                            : tr.immediate_cap_pct
                            ? `立即進場 · 上限參考價 +${tr.immediate_cap_pct}% 每日續掛`
                            : etfId && tr.filled_shares > 0 && holdActive(tr.etf_fired_date)
                            ? '部分成交 · 缺口補單中'
                            : holdActive(tr.user_hold_date)
                            ? `已手動撤單 · ${tr.user_hold_date} 後恢復`
                            : '待機盯盤'}
                        </span>
                      </div>
                    </div>
                    <EtfBasketLegs
                      legs={tr.etf_legs || []}
                      currency={ccy}
                      fired={Boolean(tr.etf_fired_date)}
                    />
                  </div>
                ))}
              </div>
            </div>

            {/* Take-Profit Tiers */}
            <div className="rounded-2xl border border-slate-800 bg-[#0E131D] p-3.5">
              <div className="mb-2.5 flex items-center justify-between">
                <h3 className="flex items-center gap-1.5 text-xs font-semibold text-amber-400">
                  <TrendingUp className="h-4 w-4" /> 三階停利與移動停利抽水
                </h3>
                <span className="font-mono-num text-[11px] text-slate-400">
                  抽水 {bot.skim_ratio_pct}%
                </span>
              </div>
              {bot.strategy_type === 'core_dca' ? (
                <div className="rounded-xl border border-slate-800 bg-[#131822] p-4 text-xs text-slate-400">
                  此機器人為「{etfId ? '核心 ETF' : '核心個股'}分批建倉」模式，不自動清空部位；若要獲利調節，可使用下方手動賣出按鈕。
                </div>
              ) : (
                <div className="space-y-2">
                  {bot.tp_tiers.map((tp) => (
                    <div
                      key={tp.tier}
                      className="rounded-xl border border-slate-800/80 bg-[#131822] px-3 py-2 text-xs"
                    >
                      <div className="flex items-center justify-between">
                        <div>
                          <div className="font-medium text-slate-200">
                            {etfId && tp.tier !== 3
                              ? `第 ${tp.tier} 階停利再平衡 (+${tp.target_profit_pct}%)`
                              : tp.label}
                          </div>
                          <div className="font-mono-num text-[11px] text-slate-400">
                            配置 {tp.filled_shares || tp.planned_shares} 股
                            {tp.tier === 3 && bot.trailing_high_price > 0
                              ? ` · 追蹤高點 ${priceText(bot.trailing_high_price)}`
                              : ''}
                          </div>
                        </div>
                        <div className="text-right">
                          <div className="font-mono-num font-bold text-white">
                            {tp.fill_price
                              ? priceText(tp.fill_price)
                              : tp.target_price
                              ? priceText(tp.target_price)
                              : '待持倉'}
                          </div>
                          <span
                            className={`text-[10px] font-medium ${
                              tp.status === 'filled'
                                ? 'text-emerald-400'
                                : tp.status === 'staged'
                                ? 'text-sky-400'
                                : tp.status === 'submitted'
                                ? 'text-amber-300'
                                : tp.status === 'cancel_pending'
                                ? 'text-purple-300'
                                : tp.status === 'unknown'
                                ? 'text-rose-400'
                                : tp.status === 'armed'
                                ? 'text-purple-400'
                                : tp.status === 'exiting'
                                ? 'text-rose-300'
                                : 'text-slate-500'
                            }`}
                          >
                            {tp.status === 'filled'
                              ? '已停利抽水'
                              : tp.status === 'staged'
                              ? '逼近預掛中'
                              : tp.status === 'submitted'
                              ? (isPaperMode ? '模擬委託中' : '券商委託中')
                              : tp.status === 'cancel_pending'
                              ? '撤單確認中'
                              : tp.status === 'unknown'
                              ? '狀態不明(待查)'
                              : holdActive(tp.user_hold_date)
                              ? `已手動撤單 · ${tp.user_hold_date} 後恢復`
                              : tp.status === 'armed'
                              ? '追蹤啟動中'
                              : tp.status === 'exiting'
                              ? '出場中（跌破停損線，跟價限價賣出）'
                              : '等待觸發'}
                          </span>
                        </div>
                      </div>
                      <EtfBasketLegs
                        legs={tp.etf_legs || []}
                        currency={ccy}
                        fired={Boolean(tp.etf_fired_date)}
                      />
                    </div>
                  ))}
                </div>
              )}
            </div>
          </div>
          )}

          {etfId && etfHoldings.length > 0 && (
            <details className="rounded-2xl border border-slate-800 bg-[#0E131D] p-3.5 text-xs">
              <summary className="cursor-pointer font-semibold text-violet-300">
                本機器人的成分股持倉（{etfHoldings.filter((c) => c.shares > 0).length}/{etfHoldings.length} 檔 · 市值{' '}
                {fmtMoney(bot.market_value_usd, ccy)}）
              </summary>
              <div className="mt-2.5 overflow-x-auto">
                <table className="w-full min-w-[520px] text-left font-mono-num">
                  <thead>
                    <tr className="border-b border-slate-800 text-[11px] text-slate-400">
                      <th className="pb-1.5 font-normal">成分股</th>
                      <th className="pb-1.5 text-right font-normal">股數</th>
                      <th className="pb-1.5 text-right font-normal">均價 / 現價</th>
                      <th className="pb-1.5 text-right font-normal">市值 / 損益</th>
                      <th className="pb-1.5 text-right font-normal">目標 / 實際權重</th>
                    </tr>
                  </thead>
                  <tbody className="divide-y divide-slate-800/70">
                    {etfHoldings.map((c) => (
                      <tr key={c.symbol}>
                        <td className="max-w-[150px] py-1.5 pr-2">
                          <div className="flex items-center gap-1.5">
                            <b className="text-white">{c.symbol}</b>
                            {c.target_weight_pct === 0 && (
                              <span
                                title="已從 ETF 移除，停利時優先賣出"
                                className="whitespace-nowrap rounded bg-amber-500/20 px-1 py-0.5 text-[9px] text-amber-300"
                              >
                                已剔除
                              </span>
                            )}
                          </div>
                          <div className="truncate text-[10px] text-slate-500">{c.name_zh}</div>
                        </td>
                        <td className="py-1.5 text-right text-slate-200">{c.shares.toLocaleString()}</td>
                        <td className="py-1.5 text-right">
                          <div className="text-sky-300">{c.avg_cost > 0 ? fmtPrice(c.avg_cost, ccy) : '—'}</div>
                          <div className="text-[10px] text-slate-400">
                            {c.current_price != null ? fmtPrice(c.current_price, ccy) : '無報價'}
                          </div>
                        </td>
                        <td className="py-1.5 text-right">
                          <div className="text-slate-200">{fmtMoney(c.market_value_usd ?? 0, ccy)}</div>
                          <div className={`text-[10px] ${colors.pnlText(c.unrealized_pnl_usd ?? 0)}`}>
                            {fmtSignedMoney(c.unrealized_pnl_usd ?? 0, ccy)}
                          </div>
                        </td>
                        <td className="py-1.5 text-right text-slate-200">
                          {c.target_weight_pct.toFixed(1)}% / {(c.actual_weight_pct ?? 0).toFixed(1)}%
                        </td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              </div>
            </details>
          )}

          {/* Inline Parameter Editor (Strategy-Specific) */}
          {editing && isClassicGrid && bot.classic_grid && (
            <ClassicGridEditPanel
              bot={bot}
              accountId={accountId}
              onPreviewOverlay={handleEditPreviewOverlay}
              onBusyChange={setEditBusy}
              onRefreshBot={onRefresh}
              onCancel={() => {
                setEditing(false)
                setEditPreviewOverlay(null)
              }}
              onSaved={async (msg) => {
                await onRefresh()
                if (msg) {
                  setEditing(false)
                  setEditPreviewOverlay(null)
                  onNotify(msg)
                }
              }}
              onNotify={onNotify}
            />
          )}
          {editing && !isClassicGrid && (
            <div className="rounded-2xl border border-amber-500/35 bg-[#0B0E14] p-4">
              <div className="mb-3 flex items-center justify-between">
                <span className="text-xs font-semibold text-amber-300">微調停利與抽水參數</span>
                <div className="flex gap-2">
                  <button
                    type="button"
                    onClick={() => setEditing(false)}
                    className="rounded-lg border border-slate-700 px-3 py-1 text-xs text-slate-300"
                  >
                    取消
                  </button>
                  <button
                    type="button"
                    disabled={busy}
                    onClick={handleSaveParams}
                    className="inline-flex items-center gap-1 rounded-lg bg-amber-500 px-3 py-1 text-xs font-bold text-slate-950"
                  >
                    <Save className="h-3.5 w-3.5" /> 儲存套用
                  </button>
                </div>
              </div>
              <div className="grid grid-cols-2 gap-3 sm:grid-cols-4">
                <label className="text-xs">
                  <span className="text-slate-400">第 1 階停利 (%)</span>
                  <input
                    type="number"
                    value={tp1}
                    onChange={(e) => setTp1(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-2.5 py-1.5 font-mono-num text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">第 2 階停利 (%)</span>
                  <input
                    type="number"
                    value={tp2}
                    onChange={(e) => setTp2(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-2.5 py-1.5 font-mono-num text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">移動停利回跌 (%)</span>
                  <input
                    type="number"
                    value={trailPct}
                    onChange={(e) => setTrailPct(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-2.5 py-1.5 font-mono-num text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">利潤抽水比例 (%)</span>
                  <input
                    type="number"
                    min={0}
                    max={100}
                    value={skimPct}
                    onChange={(e) => setSkimPct(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-slate-900 px-2.5 py-1.5 font-mono-num text-white"
                  />
                </label>
              </div>
            </div>
          )}

          {/* Action Footer */}
          <div className="flex flex-wrap items-center justify-between gap-2.5 border-t border-slate-800 pt-3.5">
            <div className="flex flex-wrap gap-2">
              <button
                type="button"
                disabled={busy}
                onClick={() => handleTogglePause()}
                className="inline-flex items-center gap-1.5 rounded-xl border border-slate-700 bg-slate-800/80 px-3 py-2 text-xs font-medium text-slate-200 hover:bg-slate-700"
              >
                {bot.status === 'paused' ? (
                  <>
                    <Play className="h-3.5 w-3.5 text-emerald-400" />{' '}
                    {bot.pause_reason === 'auto_reject_cooldown' ? '立即恢復' : '恢復運行'}
                  </>
                ) : (
                  <>
                    <Pause className="h-3.5 w-3.5 text-amber-400" /> 暫停
                  </>
                )}
              </button>
              <button
                type="button"
                disabled={busy}
                onClick={handleToggleBuys}
                title={
                  isClassicGrid
                    ? '只停止網格自動低買新單；高賣套利與止盈止損持續運作'
                    : '只停止自動買進；停利與移動停利保護持續運作'
                }
                className={`inline-flex items-center gap-1.5 rounded-xl border px-3 py-2 text-xs font-medium disabled:opacity-40 ${
                  bot.buy_paused
                    ? 'border-emerald-500/40 bg-emerald-500/15 text-emerald-200 hover:bg-emerald-500/25'
                    : 'border-slate-700 bg-slate-800/80 text-slate-200 hover:bg-slate-700'
                }`}
              >
                <TrendingDown className="h-3.5 w-3.5" />
                {isClassicGrid
                  ? bot.buy_paused
                    ? '恢復低買'
                    : '停止低買'
                  : bot.buy_paused
                  ? '恢復加碼'
                  : '停止加碼'}
              </button>
              {bot.status === 'paused' && bot.pause_reason === 'auto_reject_cooldown' && (
                <button
                  type="button"
                  disabled={busy}
                  onClick={() => handleTogglePause(true)}
                  className="inline-flex items-center gap-1.5 rounded-xl border border-amber-500/40 bg-amber-500/15 px-3 py-2 text-xs font-medium text-amber-200 hover:bg-amber-500/25"
                >
                  <Pause className="h-3.5 w-3.5 text-amber-300" /> 改為永久手動暫停
                </button>
              )}
              <button
                type="button"
                data-testid="bot-detail-edit-params-btn"
                disabled={busy || Boolean(isClassicGrid && bot.classic_grid?.exit_active)}
                onClick={() => setEditing((v) => !v)}
                className={`inline-flex items-center gap-1.5 rounded-xl border px-3 py-2 text-xs font-medium disabled:opacity-40 ${
                  editing
                    ? 'border-amber-500/50 bg-amber-500/15 text-amber-300'
                    : 'border-slate-700 bg-slate-800/80 text-slate-200 hover:bg-slate-700'
                }`}
              >
                <Sliders className="h-3.5 w-3.5" /> 調整參數
              </button>
            </div>

            <div className="flex flex-wrap gap-2">
              {bot.strategy_type !== 'classic_grid' && (
                <button
                  type="button"
                  disabled={busy}
                  onClick={() => handleManualOrder('BUY')}
                  className="rounded-xl bg-emerald-500/20 px-3 py-2 text-xs font-semibold text-emerald-300 ring-1 ring-emerald-500/40 hover:bg-emerald-500/30 disabled:opacity-40"
                >
                  手動買下一批
                </button>
              )}
              {etfId && (
                <button
                  type="button"
                  disabled={busy}
                  onClick={handleEtfExtraBuy}
                  className="rounded-xl bg-emerald-500/20 px-3 py-2 text-xs font-semibold text-emerald-300 ring-1 ring-emerald-500/40 hover:bg-emerald-500/30 disabled:opacity-40"
                >
                  加買金額
                </button>
              )}
              {etfId &&
                bot.total_shares > 0 &&
                [25, 50].map((pct) => (
                  <button
                    key={pct}
                    type="button"
                    disabled={busy}
                    onClick={() => handleManualOrder('SELL', { sell_ratio_pct: pct })}
                    className="rounded-xl bg-amber-500/20 px-3 py-2 text-xs font-semibold text-amber-300 ring-1 ring-amber-500/40 hover:bg-amber-500/30 disabled:opacity-40"
                  >
                    賣出 {pct}%
                  </button>
                ))}
              {bot.total_shares > 0 && (
                <button
                  type="button"
                  disabled={busy}
                  onClick={() => handleManualOrder('SELL')}
                  className="rounded-xl bg-amber-500/20 px-3 py-2 text-xs font-semibold text-amber-300 ring-1 ring-amber-500/40 hover:bg-amber-500/30 disabled:opacity-40"
                >
                  {etfId ? '全部賣出' : isClassicGrid ? '手動全部清倉' : '手動全部停利'}
                </button>
              )}
              <button
                type="button"
                disabled={busy}
                onClick={handleDelete}
                className="inline-flex items-center gap-1 rounded-xl border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs font-medium text-rose-300 hover:bg-rose-500/20"
              >
                <Trash2 className="h-3.5 w-3.5" /> 刪除
              </button>
            </div>
          </div>
        </div>
      </div>

      {extractOpen && (
        <ExtractGridProfitModal
          bot={bot}
          accountId={accountId}
          currency={ccy}
          onClose={() => setExtractOpen(false)}
          onExtracted={async (msg) => {
            await onRefresh()
            onNotify(msg)
          }}
        />
      )}
    </div>
  )
}
