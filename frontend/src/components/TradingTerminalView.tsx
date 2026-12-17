import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import {
  Activity,
  AlertTriangle,
  ArrowDownToLine,
  ChevronDown,
  ChevronUp,
  Clock,
  Edit3,
  Filter,
  FlaskConical,
  Pause,
  Play,
  RefreshCw,
  Search,
  Shield,
  Sliders,
  Star,
  Trash2,
  X,
} from 'lucide-react'
import { api, createIdempotencyKey } from '../api'
import type {
  BotItem,
  ColorScheme,
  DashboardSnapshot,
  KBar,
  KBarHistoryMeta,
  KBarRangeKey,
  OrderBookSnapshot,
  OrderRecord,
  PositionProtectionPlan,
  PreviewResult,
  Quote,
  ScreenerStockItem,
  StrategyType,
  WatchlistItem,
} from '../types'
import {
  accountCurrency,
  fmtAltMoney,
  fmtBotPrice,
  fmtMoney,
  fmtPrice,
  fmtShortTime,
  fmtSignedMoney,
  fmtSignedPct,
  getMarketColors,
  isLiveAccount,
  isPaperAccount as checkPaperAccount,
  isTwAccount,
} from '../utils/format'
import { getTogglePauseConfirm } from '../utils/botControls'
import { cancelReplyNotice, orderRowState, visibleOrders } from '../utils/orderDisplay'
import { orderErrorNotice, orderNotice } from '../utils/orderNotice'
import {
  blankReviewFeeText, confirmManualReversal, pendingFillReview, reportReviewError, withReviewIdempotency, type ReviewPayload,
} from '../utils/orderReview'
import { reconcileStatus, type DashboardRefresh } from '../utils/reconcileStatus'
import { isProcessingConflict, isReviewConflict } from '../utils/requestErrors'
import type { TradingFeeds } from '../utils/tradingFeeds'
import { compStatusLabel, intentDaysLabel, twSpotQueueNote, twSpotSchedule, waitCodeLabel } from '../utils/compStatus'
import { brokerWord, nextExecutionFallback, orderCheckPlace, queuedExecution, waitingBuyLabel } from '../utils/marketCopy'
import {
  DEFAULT_KBAR_RANGE,
  KBAR_RANGE_OPTIONS,
  kbarSourceBadge,
  kbarStartLabel,
} from '../utils/kbarRange'
import {
  gapFillLabel,
  isBotOfInstrument,
  isEtfBotOrder,
  isLedgerRowOfInstrument,
  isOrderOfInstrument,
  isQueueRowOfInstrument,
  pickChartBot,
  stockSymbolsOfBots,
  sumLegCost,
  type Instrument,
} from '../utils/botInstrument'
import { useAppDialog } from './AppDialogProvider'
import { brokerCashForReview, isTwT0UnconfirmedError, shouldShowTwT0ConfirmAction } from '../utils/cashDisplay'
import { mergeQuoteWithLive, type TimedLiveQuote } from '../utils/liveQuotePatch'
import { CashDeficitAckModal } from './CashDeficitAckModal'
import { CustomETFChart } from './CustomETFChart'
import { CustomETFConstituentsPanel } from './CustomETFConstituentsPanel'
import { CustomETFTradePanel } from './CustomETFTradePanel'
import { EtfBadge } from './EtfBasketLegs'
import { ExtractGridProfitModal } from './ExtractGridProfitModal'
import { GridChart, type ClassicGridChartOverlay } from './GridChart'
import { GridDepthLadder } from './GridDepthLadder'
import { MarketBookPanel } from './MarketBookPanel'
import { summarizeProtectionPlan } from './PositionProtectionModal'
import { RightTradePanel, type RightPanelMode } from './RightTradePanel'
import { TerminalWorkspaceLayout, useTerminalWorkspace } from './TerminalWorkspaceLayout'

interface TradingTerminalViewProps {
  dashboard: DashboardSnapshot
  hideBalance: boolean
  feeds: TradingFeeds
  reviewKeys: Map<string, string>
  watchlist: WatchlistItem[]
  positionProtections?: Record<string, PositionProtectionPlan>
  symbol: string
  liveQuote?: TimedLiveQuote | null
  liveOrderBooks?: Record<string, OrderBookSnapshot>
  activeBookFocus?: Record<string, { symbol: string; lot: 'common' | 'odd' }>
  wsConnected?: boolean
  onBookFocusReclaimed?: (streamKey: string, normSym: string, lot: 'common' | 'odd') => void
  activeCustomEtfId?: string | null
  onSymbolChange: (sym: string) => void
  onSelectCustomEtf?: (etfId: string | null, ticker?: string) => void
  onOpenProtection?: (symbol: string) => void
  onToggleWatchlist?: (item: {
    symbol: string
    name_zh?: string
    sector?: string
    category?: string
    inWatchlist: boolean
  }) => Promise<void>
  onOpenScreener?: () => void
  rightMode: RightPanelMode
  onRightModeChange: (m: RightPanelMode) => void
  colorScheme: ColorScheme
  onSelectBotDetail: (bot: BotItem) => void
  onRefresh: DashboardRefresh
  onOpenWallet: () => void
  onOpenCustomETF?: () => void
  onManageCustomETF?: (etfId: string) => void
  onDeleteCustomETF?: (etfId: string) => Promise<boolean>
  deletingCustomEtfId?: string | null
  onNotify: (msg: string) => void
  refreshKey: number
}

type DockTab = 'bots' | 'compensation' | 'positions' | 'orders' | 'ledger'

export function TradingTerminalView({
  dashboard,
  hideBalance,
  feeds,
  reviewKeys,
  watchlist,
  positionProtections = {},
  symbol,
  liveQuote = null,
  liveOrderBooks = {},
  activeBookFocus = {},
  wsConnected = false,
  onBookFocusReclaimed,
  activeCustomEtfId = null,
  onSymbolChange,
  onSelectCustomEtf,
  onOpenProtection,
  onToggleWatchlist,
  onOpenScreener,
  rightMode,
  onRightModeChange,
  colorScheme,
  onSelectBotDetail,
  onRefresh,
  onOpenWallet,
  onOpenCustomETF,
  onManageCustomETF,
  onDeleteCustomETF,
  deletingCustomEtfId = null,
  onNotify: notify,
  refreshKey,
}: TradingTerminalViewProps) {
  const dialog = useAppDialog()
  const onNotify = useCallback((message: string) => notify(orderNotice(message)), [notify])
  const colors = getMarketColors(colorScheme)
  const acctId = dashboard.account?.account_id || dashboard.broker.broker_type
  const isPaperAccount = checkPaperAccount(acctId)
  const isTw = isTwAccount(acctId)
  const ccy = dashboard.account?.currency || accountCurrency(acctId)
  const fxRate = dashboard.summary.usd_twd_rate || 32.5

  const [range, setRange] = useState<KBarRangeKey>(DEFAULT_KBAR_RANGE)
  const [bars, setBars] = useState<KBar[]>([])
  const [kbarMeta, setKbarMeta] = useState<{ source?: string; history?: KBarHistoryMeta } | null>(null)
  const [loadingBars, setLoadingBars] = useState(true)
  const [quote, setQuote] = useState<Quote | null>(null)
  const [customSearch, setCustomSearch] = useState('')
  const [pickerOpen, setPickerOpen] = useState(false)
  const pickerRef = useRef<HTMLDivElement | null>(null)
  const [remoteResult, setRemoteResult] = useState<{ query: string; items: ScreenerStockItem[] }>({
    query: '',
    items: [],
  })
  const [remoteSearching, setRemoteSearching] = useState(false)
  const [starBusySyms, setStarBusySyms] = useState<Record<string, boolean>>({})
  const [mobileChartOpen, setMobileChartOpen] = useState(true)
  const [etfKbarMeta, setEtfKbarMeta] = useState<{
    etfId: string
    high52w: number
    low52w: number
    drawdownPct: number
    virtualNav: number
    dayChangePct: number
    navVerified: boolean
  } | null>(null)
  const etfActionSeqRef = useRef(0)
  const rowActionInFlightRef = useRef<Set<string>>(new Set())
  const [etfActionPrefill, setEtfActionPrefill] = useState<{
    etfId: string
    action: 'BUY' | 'SELL' | 'REBALANCE'
    seq: number
  } | null>(null)

  const customEtfs = dashboard.custom_etfs || []
  const activeCustomEtf = activeCustomEtfId
    ? customEtfs.find((e) => e.id === activeCustomEtfId) || null
    : null
  const activeCustomEtfOnScreenId = activeCustomEtf?.id ?? null
  const activeEtfConstituentSet = activeCustomEtf
    ? new Set(activeCustomEtf.constituents.map((c) => c.symbol))
    : null

  const handleEtfMetaLoaded = useCallback(
    (meta: {
      etfId: string
      high52w: number
      low52w: number
      drawdownPct: number
      virtualNav: number
      dayChangePct: number
      navVerified: boolean
    }) => {
      setEtfKbarMeta(meta)
    },
    []
  )

  // Live preview overlay when creating a bot inside RightTradePanel
  const [livePreview, setLivePreview] = useState<PreviewResult | null>(null)
  const [previewStrategy, setPreviewStrategy] = useState<StrategyType>('wide_grid')
  const [classicPreviewOverlay, setClassicPreviewOverlay] = useState<ClassicGridChartOverlay | null>(null)
  const [selectedChartBotId, setSelectedChartBotId] = useState<string | null>(null)
  const [extractModalBot, setExtractModalBot] = useState<BotItem | null>(null)
  const [etfMiddleView, setEtfMiddleView] = useState<'ladder' | 'constituents'>('ladder')
  const { config: workspaceConfig, updateConfig: updateWorkspaceConfig } = useTerminalWorkspace()

  // Spot ticket pre-fill state (tagged with symbol + monotonic seq so prefills apply once & never clobber edits!)
  const spotPrefillSeqRef = useRef(0)
  const [spotPrefill, setSpotPrefill] = useState<{
    seq?: number
    symbol?: string
    action?: 'BUY' | 'SELL'
    qty?: number
    limitPrice?: number | null
  }>({})
  const prevSymbolKeyRef = useRef<string>(`${acctId}:${symbol}`)

  // Bottom dock state
  const [dockTab, setDockTab] = useState<DockTab>('bots')
  const [onlyCurrentSymbol, setOnlyCurrentSymbol] = useState(false)
  const { orders, ledger } = feeds
  const [reviewConflict, setReviewConflict] = useState('')
  const [syncingBroker, setSyncingBroker] = useState(false)
  const [applyingCashSync, setApplyingCashSync] = useState(false)
  const [deficitAckOpen, setDeficitAckOpen] = useState(false)
  const [busyActionIds, setBusyActionIds] = useState<Record<string, boolean>>({})

  useEffect(() => {
    setDeficitAckOpen(false)
  }, [acctId])
  const isBusyAction = (id: string) => Boolean(busyActionIds[id])
  const setRowBusy = (id: string, busy: boolean) => {
    setBusyActionIds((prev) => {
      if (busy) return { ...prev, [id]: true }
      if (!prev[id]) return prev
      const next = { ...prev }
      delete next[id]
      return next
    })
  }
  const resolveReview = (o: OrderRecord, input: ReviewPayload) =>
    withReviewIdempotency(reviewKeys, acctId, o, input, createIdempotencyKey, (key, request) =>
      api.resolveReviewOrder(o.id, request, acctId, key)
    )

  const handleReviewError = (action: string, error: unknown, order: OrderRecord) =>
    reportReviewError(action, error, order, message => {
      if (isProcessingConflict(error)) void dialog.alert({ title: `${order.symbol} 核對處理中`, message })
      else if (isReviewConflict(error)) setReviewConflict(order.symbol + ' ' + message)
      else onNotify(message)
    }, onRefresh)

  const handleManualReversal = async (o: OrderRecord) => {
    if (rowActionInFlightRef.current.has(o.id)) return
    rowActionInFlightRef.current.add(o.id)
    try {
      const res = await confirmManualReversal(reviewKeys, acctId, o, createIdempotencyKey,
        () => dialog.confirm({
          title: '確認沖銷人工補登',
          message: `確定要還原 ${o.symbol} ${o.action === 'BUY' ? '買進' : '賣出'}上次人工補登前的帳本與餘額嗎？沖銷只影響本機帳本，不會撤銷券商成交。`,
          confirmText: '確認沖銷',
          tone: 'danger',
        }),
        (key, request) => {
          setRowBusy(o.id, true)
          return api.reverseManualFill(o.id, request, acctId, key)
        })
      if (!res) return
      if (!res.ok) throw new Error('沖銷結果待確認，請核對帳本和資金餘額。')
      onNotify(`已沖銷 ${o.symbol} 人工補登並還原帳本。` +
        (res.order.tentative_fill_price ? '成交價仍為暫估，請核對正式成交明細。' : ''))
      await onRefresh().catch(() => onNotify('沖銷已完成，請重新整理後核對帳本。'))
    } catch (error) {
      await handleReviewError('沖銷', error, o)
    } finally {
      rowActionInFlightRef.current.delete(o.id)
      setRowBusy(o.id, false)
    }
  }

  const handleReviewFill = async (o: OrderRecord, feeOnly: boolean) => {
    if (rowActionInFlightRef.current.has(o.id)) return
    rowActionInFlightRef.current.add(o.id)
    const { filled: previous, full } = orderRowState(o)
    const action = feeOnly ? '補登手續費' : full ? '確認成交價與手續費' : '補登成交'
    try {
      if (feeOnly && !full) return
      const pending = pendingFillReview(reviewKeys, acctId, o, feeOnly)
      const retryHint = pending ? '已帶入前次尚待確認的內容，請先核對委託與帳款。' : ''
      let fillPrice: number | undefined
      let fee: number | undefined
      let quantity = o.quantity
      let brokerId: string | undefined
      if (!feeOnly) {
        const input = await dialog.prompt({
          title: full ? '確認成交價與手續費（步驟 1/2）' : '補登已成交',
          message: retryHint + (o.tentative_fill_price ? '目前入帳價格為暫估值，請先核對正式成交明細。' : '') +
            `請輸入${orderCheckPlace(acctId)}顯示的 ${o.symbol} 實際成交均價（${ccy}，最多四位小數）。`,
          defaultValue: String(pending?.fill_price ?? o.fill_price ?? (full ? '' : o.limit_price)),
          inputMode: 'decimal',
          confirmText: '下一步',
        })
        if (input === null) return
        fillPrice = Number(input)
        if (!/^\d+(?:\.\d{1,4})?$/.test(input.trim()) || !Number.isFinite(fillPrice) || fillPrice <= 0) {
          onNotify('未更新帳本，帳款與圈存未變更。請輸入大於 0 的成交均價，最多四位小數。')
          return
        }
      }
      if (full) {
        const input = await dialog.prompt({
          title: feeOnly ? '僅補登手續費（保留待確認成交價）' : '確認成交價與手續費（步驟 2/2）',
          message: feeOnly
            ? retryHint + `請輸入 ${o.symbol} 實際累計手續費（${ccy}）。保留原成交價，暫估價格仍待券商確認。`
            : `請輸入實際累計手續費（${ccy}）。留空${blankReviewFeeText(o, ccy)}。`,
          defaultValue: String(pending?.fee_usd ?? ''),
          placeholder: feeOnly ? undefined : `目前已入帳 ${ccy} ${o.booked_fee_usd}`,
          inputMode: 'decimal',
          confirmText: '下一步',
        })
        if (input === null) return
        if (feeOnly || input.trim()) {
          fee = Number(input)
          if (!/^\d+(?:\.\d+)?$/.test(input.trim()) || !Number.isFinite(fee) || fee < 0) {
            onNotify('未更新帳本，帳款與圈存未變更。請填寫實際累計手續費，免手續費請輸入 0。')
            return
          }
        }
      } else {
        const input = await dialog.prompt({
          title: '補登累計成交股數',
          message: `已入帳 ${previous} 股，請輸入累計成交總股數（上限 ${o.quantity} 股）。`,
          defaultValue: String(pending?.filled_quantity ?? o.quantity),
          inputMode: 'numeric',
          confirmText: '下一步',
        })
        if (input === null) return
        quantity = Number(input)
        if (!Number.isSafeInteger(quantity) || quantity <= previous || quantity > o.quantity) {
          onNotify(`未更新帳本，帳款與圈存未變更。請輸入 ${previous + 1} 至 ${o.quantity} 之間的整數股數。`)
          return
        }
        if (!o.broker_order_id) {
          const id = await dialog.prompt({
            title: '補登券商委託單號',
            message: `請輸入${orderCheckPlace(acctId)}顯示的委託單號，方便後續核對（可留空）。`,
            defaultValue: pending?.broker_order_id ?? '',
            confirmText: '下一步',
          })
          if (id === null) return
          brokerId = id.trim() || undefined
        }
      }
      const summary = `${o.symbol} ${o.action === 'BUY' ? '買進' : '賣出'} ${quantity} 股`
      const feeSummary = fee !== undefined ? `，累計手續費 ${ccy} ${fee}`
        : full ? `，${blankReviewFeeText(o, ccy)}` : ''
      const confirmed = await dialog.confirm({
        title: action,
        message: feeOnly
          ? `${summary}，僅補登累計手續費 ${ccy} ${fee}，保留原成交價，待確認價格將繼續自動對帳。確定更新帳本？`
          : `${summary}，成交均價 ${ccy} ${fillPrice}${feeSummary}。確定更新帳本？`,
        confirmText: action,
        tone: 'warning',
      })
      if (!confirmed) return
      setRowBusy(o.id, true)
      const res = await resolveReview(o, {
        action: 'mark_filled',
        filled_quantity: quantity,
        ...(feeOnly ? { fee_only: true } : { fill_price: fillPrice }),
        fee_usd: fee,
        broker_order_id: brokerId,
        note: `人工核對${action}`,
      })
      if (!res.ok) throw new Error(res.warning || '補登結果待核對。')
      const notice = feeOnly
        ? `已補登 ${o.symbol} 手續費。原成交價已保留。${res.order.tentative_fill_price ? '系統將繼續核對券商正式成交價。' : ''}`
        : `已${action}，${summary}，成交均價 ${ccy} ${fillPrice}。`
      onNotify(notice + (res.warning ? orderNotice(res.warning, o) : ''))
      await onRefresh().catch(() => onNotify('帳本已更新，畫面尚未同步，請重新整理後核對。'))
    } catch (error) {
      await handleReviewError(action, error, o)
    } finally {
      rowActionInFlightRef.current.delete(o.id)
      setRowBusy(o.id, false)
    }
  }

  const handleManualBrokerSync = async () => {
    setSyncingBroker(true)
    try {
      const res = await api.syncBroker(acctId)
      const { message } = reconcileStatus(res.reconciliation, isPaperAccount)
      onNotify(
        res.synced_events.length > 0
          ? `已更新 ${res.synced_events.length} 筆委託。${message}`
          : message
      )
      await onRefresh(res.reconciliation ?? null).catch(() => onNotify('同步後畫面尚未更新，請重新整理並核對庫存與餘額。'))
    } catch (e) {
      onNotify(orderErrorNotice('券商同步結果', e))
      await onRefresh(null).catch(() => {})
    } finally {
      setSyncingBroker(false)
    }
  }

  const handleApplyCashSync = async (confirmTwT0Settled = false) => {
    if (confirmTwT0Settled) {
      const t0Amt = dashboard.reconciliation?.cash?.tw_t0_pending_amount_twd
      const t0Side = dashboard.reconciliation?.cash?.tw_t0_pending_side
      const sideAction = t0Side === 'recv' ? '應收交割款已實際入帳' : '應付交割款已實際扣款'
      const amtLine =
        t0Amt && t0Amt > 0 ? `今日待確認交割金額：${fmtMoney(t0Amt, ccy)}（${t0Side === 'recv' ? '賣出應收' : '買進應付'}）\n\n` : ''
      const ok = await dialog.confirm({
        title: `確認今日台股交割${t0Side === 'recv' ? '已入帳' : '已扣款'}並套用餘額`,
        message: `${amtLine}請先確認永豐網銀已完成今日${sideAction}，確認後將立即套用最新券商交割戶餘額。`,
        confirmText: `我已確認${t0Side === 'recv' ? '已入帳' : '已扣款'}，立即套用`,
        tone: 'warning',
      })
      if (!ok) return
    }
    setApplyingCashSync(true)
    let triggerT0Prompt = false
    try {
      const res = await api.applyBrokerCashSync(acctId, confirmTwT0Settled)
      onNotify(
        `已套用券商交割戶餘額：${fmtMoney(res.previous_broker_cash_usd, ccy)} → ${fmtMoney(res.new_broker_cash_usd, ccy)}（差額 ${fmtSignedMoney(res.delta_usd, ccy)}）`
      )
      await onRefresh(res.reconciliation ?? null).catch(() => onNotify('已套用餘額，畫面尚未更新。請重新整理並核對帳款。'))
    } catch (e) {
      const msg = orderNotice(e)
      await onRefresh(null).catch(() => {})
      if (!confirmTwT0Settled && isTw && isTwT0UnconfirmedError(msg)) {
        triggerT0Prompt = true
      } else {
        onNotify(orderErrorNotice('套用資金結果', e))
      }
    } finally {
      setApplyingCashSync(false)
    }
    if (triggerT0Prompt) {
      await handleApplyCashSync(true)
    }
  }

  // Fetch K-bars & Quote for active stock symbol (skip & clear stale quote/bars when viewing a Custom ETF!)
  useEffect(() => {
    if (activeCustomEtfOnScreenId) {
      // P11 P2-1: Clear stale stock quote & replace prevSymbolKeyRef so returning to the same stock
      // NEVER initializes RightTradePanel limit price with an old pre-ETF quote!
      prevSymbolKeyRef.current = `etf:${activeCustomEtfOnScreenId}`
      setQuote(null)
      setBars([])
      setLoadingBars(false)
      return
    }
    let alive = true
    const symKey = `${acctId}:${symbol}`
    if (prevSymbolKeyRef.current !== symKey) {
      prevSymbolKeyRef.current = symKey
      setQuote(null)
      setBars([])
      setKbarMeta(null)
      setLivePreview(null)
      setClassicPreviewOverlay(null)
      setLoadingBars(true)
    }
    api
      .getKBars(symbol, 120, acctId, range)
      .then((res) => {
        if (!alive) return
        if (res.quote?.symbol === symbol) {
          setBars(res.bars)
          setQuote(res.quote)
          setKbarMeta({ source: res.data_source, history: res.history })
        }
        setLoadingBars(false)
      })
      .catch(() => {
        if (alive) setLoadingBars(false)
      })
    return () => {
      alive = false
    }
  }, [symbol, range, refreshKey, acctId, activeCustomEtfOnScreenId])

  // Clear stale Custom ETF K-bar meta when switching ETF or account
  useEffect(() => {
    if (!activeCustomEtfId || (etfKbarMeta && etfKbarMeta.etfId !== activeCustomEtfId)) {
      setEtfKbarMeta(null)
    }
  }, [activeCustomEtfId, acctId, etfKbarMeta])

  // P11 P2-2: Clear stale cross-mode prefills whenever switching between stock & Custom ETF or changing symbols!
  useEffect(() => {
    if (activeCustomEtfId) {
      setSpotPrefill({})
    } else {
      setEtfActionPrefill(null)
    }
  }, [activeCustomEtfId])

  const handleSpotPrefillApplied = useCallback(() => {
    setSpotPrefill({})
  }, [])

  const handleEtfActionPrefillApplied = useCallback(() => {
    setEtfActionPrefill(null)
  }, [])

  const handlePreviewUpdate = useCallback(
    (preview: PreviewResult | null, strategy: StrategyType) => {
      setLivePreview(preview)
      setPreviewStrategy(strategy)
    },
    []
  )

  const regularWatchlist = watchlist.filter((w) => !w.is_custom_etf && w.category !== 'custom_etf')
  const activeWatchItem = activeCustomEtf
    ? watchlist.find((w) => w.custom_etf_id === activeCustomEtf.id)
    : regularWatchlist.find((w) => w.symbol === symbol)
  const matchedQuote = !activeCustomEtf && quote && quote.symbol === symbol ? quote : null
  const matchedLiveQuote =
    !activeCustomEtf && liveQuote && liveQuote.quote.symbol.toUpperCase() === symbol.toUpperCase()
      ? liveQuote
      : null
  const mergedStockQuote = mergeQuoteWithLive(matchedQuote, matchedLiveQuote)
  // R5 P3-1: On non-paper accounts, NEVER accept built-in static snapshot placeholders as live prices
  // or allow them to pre-fill the live order limit input!
  const usableMatchedQuote =
    mergedStockQuote &&
    (isPaperAccount ||
      ((mergedStockQuote.source === 'shioaji_us' ||
        mergedStockQuote.source === 'shioaji_tw' ||
        mergedStockQuote.source === 'yahoo') &&
        !mergedStockQuote.is_override))
      ? mergedStockQuote
      : null
  const usableWatchItem =
    activeWatchItem &&
    (isPaperAccount ||
      (!activeWatchItem.quote_unavailable && activeWatchItem.source !== 'snapshot'))
      ? activeWatchItem
      : null
  const matchedEtfMeta =
    activeCustomEtf && etfKbarMeta && etfKbarMeta.etfId === activeCustomEtf.id
      ? etfKbarMeta
      : null
  const etfNavVerified = activeCustomEtf ? activeCustomEtf.nav_verified !== false : false
  const etfNavReady = activeCustomEtf ? isPaperAccount || etfNavVerified : false
  const currentPrice = activeCustomEtf
    ? etfNavReady
      ? activeCustomEtf.virtual_nav
      : 0
    : usableMatchedQuote?.price ?? usableWatchItem?.price ?? 0
  const priceReady = activeCustomEtf ? etfNavReady && currentPrice > 0 : currentPrice > 0
  const changePct = activeCustomEtf
    ? etfNavReady && etfNavVerified
      ? activeCustomEtf.day_change_pct
      : 0
    : usableMatchedQuote?.change_pct ?? usableWatchItem?.change_pct ?? 0
  // P11 P3-5: Bound ETF 52W High/Low/Drawdown dynamically with live `currentPrice` so metrics
  // stay up-to-date even when the chart is temporarily inspecting an individual constituent!
  const rawEtfHigh52w = activeCustomEtf
    ? etfNavVerified
      ? matchedEtfMeta?.high52w || usableWatchItem?.high_52w || 0
      : 0
    : 0
  const rawEtfLow52w = activeCustomEtf
    ? etfNavVerified
      ? matchedEtfMeta?.low52w || usableWatchItem?.low_52w || 0
      : 0
    : 0
  const high52w = activeCustomEtf
    ? rawEtfHigh52w > 0 && currentPrice > 0
      ? Math.max(rawEtfHigh52w, currentPrice)
      : rawEtfHigh52w
    : usableMatchedQuote?.high_52w ?? usableWatchItem?.high_52w ?? 0
  const low52w = activeCustomEtf
    ? rawEtfLow52w > 0 && currentPrice > 0
      ? Math.min(rawEtfLow52w, currentPrice)
      : rawEtfLow52w
    : usableMatchedQuote?.low_52w ?? usableWatchItem?.low_52w ?? 0
  const drawdownPct = activeCustomEtf
    ? high52w > 0 && currentPrice > 0
      ? ((currentPrice - high52w) / high52w) * 100
      : 0
    : usableMatchedQuote?.drawdown_pct ?? usableWatchItem?.drawdown_pct ?? 0

  // Determine which grid lines to show on Chart & Middle Depth Ladder:
  // Strict mutual exclusion so Classic Grid preview/bot NEVER mixes with Wide Grid preview/bot!
  const instrument: Instrument = {
    symbol: activeCustomEtf ? activeCustomEtf.ticker : symbol,
    customEtfId: activeCustomEtfOnScreenId,
  }
  const symbolBots = useMemo(
    () => dashboard.bots.filter((b) => isBotOfInstrument(b, instrument)),
    [dashboard.bots, instrument.symbol, instrument.customEtfId]
  )
  const activeBotForSymbol = useMemo(() => {
    if (selectedChartBotId) {
      const explicit = symbolBots.find((b) => b.id === selectedChartBotId)
      if (explicit) return explicit
    }
    return pickChartBot(dashboard.bots, instrument)
  }, [selectedChartBotId, symbolBots, dashboard.bots, instrument])

  const heldManualForSymbol = activeCustomEtf
    ? null
    : (dashboard.manual_positions || []).find((p) => p.symbol === symbol) || null
  const activeProtectionPlan =
    !activeCustomEtf && symbol ? positionProtections[symbol.toUpperCase()] || null : null
  const activeProtectionSummary = summarizeProtectionPlan(activeProtectionPlan)

  // A preview still in state from the previous stock / ETF must never be drawn on this one
  const activePreview =
    livePreview && (livePreview.custom_etf_id ?? null) === activeCustomEtfOnScreenId ? livePreview : null
  const hasClassicPreview =
    !activeCustomEtfOnScreenId && Boolean(classicPreviewOverlay && classicPreviewOverlay.gridPrices.length >= 2)
  const isSelectedBotClassic = activeBotForSymbol?.strategy_type === 'classic_grid' && Boolean(activeBotForSymbol.classic_grid)

  // Strict isolation: when previewing OR viewing a Classic Grid, suppress WideGrid tranches/tpTiers completely!
  const chartTranches = hasClassicPreview
    ? []
    : activePreview
    ? activePreview.tranches
    : isSelectedBotClassic
    ? []
    : activeBotForSymbol?.tranches || []
  const chartTpTiers = hasClassicPreview
    ? []
    : activePreview
    ? previewStrategy === 'wide_grid'
      ? activePreview.tp_preview_after_t1
      : []
    : isSelectedBotClassic
    ? []
    : activeBotForSymbol?.tp_tiers || []
  const chartAvgCost = hasClassicPreview
    ? 0
    : activePreview
    ? activePreview.tranches[0]?.trigger_price || 0
    : activeBotForSymbol?.avg_cost || heldManualForSymbol?.avg_cost || 0
  const effectiveClassicOverlay = useMemo<ClassicGridChartOverlay | null>(() => {
    if (activeCustomEtfOnScreenId) return null
    if (hasClassicPreview && classicPreviewOverlay) {
      return classicPreviewOverlay
    }
    // When user is actively previewing a WideGrid / CoreDCA bot, do NOT overlay an old ClassicGrid!
    if (activePreview) return null
    if (isSelectedBotClassic && activeBotForSymbol?.classic_grid) {
      const cg = activeBotForSymbol.classic_grid
      const prices = (cg.grid_prices || []).filter((p) => Number.isFinite(p) && p > 0)
      if (prices.length >= 2) {
        return {
          gridPrices: prices,
          currentPrice: currentPrice || activeBotForSymbol.current_price || prices[0],
          perGridShares: cg.per_grid_shares,
          isPreview: false,
          takeProfit: cg.take_profit_price ?? null,
          stopLoss: cg.stop_loss_price ?? null,
          triggerPrice: cg.trigger_price ?? null,
        }
      }
    }
    return null
  }, [activeCustomEtfOnScreenId, hasClassicPreview, classicPreviewOverlay, activePreview, isSelectedBotClassic, activeBotForSymbol, currentPrice])
  const etfGrid = useMemo(
    () =>
      activeCustomEtfOnScreenId && (activePreview || activeBotForSymbol)
        ? {
            tranches: chartTranches,
            tpTiers: chartTpTiers,
            avgCost: chartAvgCost,
            isPreview: Boolean(activePreview),
          }
        : null,
    // The chart* values derive only from these
    [activeCustomEtfOnScreenId, activePreview, previewStrategy, activeBotForSymbol]
  )

  const rawLatestBar = bars.length > 0 ? bars[bars.length - 1] : null
  // Audit P2-1: Always gate in-place candle updates strictly by the active market session date (`et_date_str`)
  // and `is_rth`, never by `history.end_date`, so yesterday's historical candle can never be mutated at open!
  const liveStitchDate = dashboard.market_session?.et_date_str || null
  const canLiveStitchBar = Boolean(
    !activeCustomEtf &&
      rawLatestBar &&
      currentPrice > 0 &&
      usableMatchedQuote &&
      !usableMatchedQuote.is_stale &&
      usableMatchedQuote.source !== 'snapshot' &&
      dashboard.market_session?.is_rth &&
      liveStitchDate &&
      rawLatestBar.time === liveStitchDate
  )
  const latestBar =
    rawLatestBar && canLiveStitchBar
      ? {
          ...rawLatestBar,
          high: Math.max(rawLatestBar.high, currentPrice),
          low: Math.min(rawLatestBar.low, currentPrice),
          close: currentPrice,
        }
      : rawLatestBar

  const heldCustomEtfs = customEtfs.filter((e) => (e.total_shares ?? 0) > 0 || (e.market_value_usd ?? 0) > 0)
  const activeDisplayTicker = activeCustomEtf ? activeCustomEtf.ticker : symbol
  const compQueue = dashboard.compensation_queue || []
  const activeCompSig = useMemo(
    () =>
      compQueue
        .filter((c) => c.status === 'queued' || c.status === 'processing' || c.status === 'resting_limit')
        .map((c) => `${c.id}:${c.status}:${c.action}:${c.quantity}:${c.budget_cap_usd ?? 0}`)
        .sort()
        .join('|'),
    [compQueue]
  )
  const activeBotsReserveSig = useMemo(
    () =>
      (dashboard.bots || [])
        .map((b) => {
          const t3 = b.tp_tiers?.[2]
          const t3Sig = t3 ? `${t3.exit_active ? 1 : 0}/${t3.etf_fired_date ?? ''}/${t3.status}` : ''
          const trSig = b.tranches
            .map(
              (t) =>
                `${t.status}/${t.planned_shares}/${t.filled_shares}/${t.trigger_price}/${t.allocated_usd}/${(t.etf_legs || [])
                  .map((l) => `${l.filled_shares}:${l.filled_value_usd}:${l.halt_reason || ''}`)
                  .join(';')}`
            )
            .join(',')
          const cgSig = b.classic_grid
            ? `${b.classic_grid.exit_active ? 1 : 0}/${b.classic_grid.per_grid_shares}/${b.classic_grid.levels
                .map((l) => `${l.buy_price}:${l.holding_shares}`)
                .join(',')}`
            : ''
          return `${b.id}:${b.status}:${b.is_paused ? 1 : 0}:${b.buy_paused ? 1 : 0}:${b.budget_usd}:${b.total_cost_basis}:${t3Sig}:${trSig}:${cgSig}`
        })
        .sort()
        .join('|'),
    [dashboard.bots]
  )
  const riskSettingsSig = `${dashboard.settings.buy_cash_buffer_pct ?? 0}|${dashboard.settings.strict_live_balance_check ? 1 : 0}|${dashboard.settings.block_buy_on_cash_mismatch ? 1 : 0}`
  const queuedCompCount = compQueue.filter((c) => c.status === 'queued').length
  const activeCompCount = queuedCompCount
  const filteredComp = onlyCurrentSymbol
    ? compQueue.filter((c) => isQueueRowOfInstrument(c, instrument, dashboard.bots))
    : compQueue
  const filteredBots = onlyCurrentSymbol
    ? dashboard.bots.filter((b) => isBotOfInstrument(b, instrument))
    : dashboard.bots
  const filteredManual = onlyCurrentSymbol
    ? activeEtfConstituentSet
      ? (dashboard.manual_positions || []).filter((m) => activeEtfConstituentSet.has(m.symbol))
      : (dashboard.manual_positions || []).filter((m) => m.symbol === symbol)
    : dashboard.manual_positions || []
  const filteredHeldEtfs = onlyCurrentSymbol
    ? activeCustomEtf
      ? heldCustomEtfs.filter((e) => e.id === activeCustomEtf.id)
      : heldCustomEtfs.filter((e) => e.constituents.some((c) => c.symbol === symbol))
    : heldCustomEtfs
  const filteredOrders = onlyCurrentSymbol
    ? orders.filter((o) => isOrderOfInstrument(o, instrument, dashboard.bots))
    : orders
  const filteredLedger = onlyCurrentSymbol
    ? ledger.filter((l) => isLedgerRowOfInstrument(l, instrument, dashboard.bots))
    : ledger

  const pickerQuery = customSearch.trim().toLowerCase()
  const pickerEtfQuery = pickerQuery.replace(/^\$/, '').trim()
  const pickerCustomEtfs = pickerEtfQuery
    ? customEtfs.filter(
        (e) =>
          e.ticker.toLowerCase().includes(pickerEtfQuery) ||
          e.name.toLowerCase().includes(pickerEtfQuery) ||
          (e.theme_label || '').toLowerCase().includes(pickerEtfQuery)
      )
    : customEtfs
  const pickerStocks = pickerQuery
    ? regularWatchlist.filter(
        (w) =>
          w.symbol.toLowerCase().includes(pickerQuery) ||
          w.name_zh.toLowerCase().includes(pickerQuery) ||
          w.theme.toLowerCase().includes(pickerQuery)
      )
    : regularWatchlist

  const watchlistSymbolSet = useMemo(
    () => new Set(regularWatchlist.map((w) => w.symbol.toUpperCase())),
    [regularWatchlist]
  )
  const activeInWatchlist = !activeCustomEtf && watchlistSymbolSet.has(symbol.toUpperCase())
  const cleanRemoteQuery = customSearch.trim().replace(/^\$/, '')

  // P3-5: Close symbol picker dropdown on Escape key or outside click
  useEffect(() => {
    if (!pickerOpen) return
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape') setPickerOpen(false)
    }
    const onMouseDown = (e: MouseEvent) => {
      if (pickerRef.current && !pickerRef.current.contains(e.target as Node)) {
        setPickerOpen(false)
      }
    }
    document.addEventListener('keydown', onKeyDown)
    document.addEventListener('mousedown', onMouseDown)
    return () => {
      document.removeEventListener('keydown', onKeyDown)
      document.removeEventListener('mousedown', onMouseDown)
    }
  }, [pickerOpen])

  // Live full-universe search inside the ticker picker dropdown (TW ~2,000+ / US ~220+)
  // P2-6: Clear stale matches immediately whenever search text changes and tag responses with query string.
  useEffect(() => {
    setRemoteResult({ query: '', items: [] })
    if (!pickerOpen || !cleanRemoteQuery) {
      setRemoteSearching(false)
      return
    }
    const q = cleanRemoteQuery
    const ctrl = new AbortController()
    const timer = window.setTimeout(() => {
      setRemoteSearching(true)
      api
        .queryScreenerStocks(
          {
            market: isTw ? 'TW' : 'US',
            q,
            sort_by: 'market_cap',
            sort_dir: 'desc',
            limit: 12,
            offset: 0,
          },
          acctId,
          ctrl.signal
        )
        .then((res) => {
          if (ctrl.signal.aborted) return
          setRemoteResult({ query: q, items: res.items || [] })
        })
        .catch(() => {
          if (!ctrl.signal.aborted) setRemoteResult({ query: q, items: [] })
        })
        .finally(() => {
          if (!ctrl.signal.aborted) setRemoteSearching(false)
        })
    }, 180)
    return () => {
      window.clearTimeout(timer)
      ctrl.abort()
    }
  }, [pickerOpen, cleanRemoteQuery, isTw, acctId])

  const remoteExtraMatches = useMemo(() => {
    if (!cleanRemoteQuery || remoteResult.query !== cleanRemoteQuery) return []
    return remoteResult.items.filter((m) => !watchlistSymbolSet.has(m.symbol.toUpperCase()))
  }, [remoteResult, cleanRemoteQuery, watchlistSymbolSet])

  const handleStarToggle = async (item: {
    symbol: string
    name_zh?: string
    sector?: string
    category?: string
    inWatchlist: boolean
  }) => {
    if (!onToggleWatchlist) return
    const sym = item.symbol.toUpperCase()
    if (starBusySyms[sym]) return
    setStarBusySyms((prev) => ({ ...prev, [sym]: true }))
    try {
      await onToggleWatchlist(item)
    } catch {
      // handled by parent notify
    } finally {
      setStarBusySyms((prev) => {
        if (!prev[sym]) return prev
        const next = { ...prev }
        delete next[sym]
        return next
      })
    }
  }

  const cleanSearchRaw = customSearch.trim().toUpperCase()
  const cleanSearchToken = cleanSearchRaw.startsWith('$')
    ? cleanSearchRaw.slice(1).trim()
    : cleanSearchRaw
  const isValidMarketStockToken = (tok: string) =>
    isTw ? /^\d{4,6}[A-Z]?$/.test(tok) : /^[A-Z][A-Z0-9.-]{0,9}$/.test(tok)
  // Phase 11 R2 P2-B: Exact Custom ETF ticker (e.g. MYETF, USDEF, USCYB, USBIO, USCHIPS) wins on Enter
  // UNLESS the symbol is a protected real stock (built-in catalog, constituent, held bot/manual position,
  // or TW numeric stock code). Any other stock remains reachable via the "直接前往個股" button in the dropdown!
  const protectedRealStocks = useMemo(() => {
    const s = new Set<string>()
    for (const w of regularWatchlist) s.add(w.symbol.toUpperCase())
    for (const e of customEtfs) {
      for (const c of e.constituents || []) s.add(c.symbol.toUpperCase())
    }
    for (const sym of stockSymbolsOfBots(dashboard.bots || [])) s.add(sym)
    for (const m of dashboard.manual_positions || []) {
      if (m.symbol) s.add(m.symbol.toUpperCase())
    }
    return s
  }, [regularWatchlist, customEtfs, dashboard.bots, dashboard.manual_positions])
  const isProtectedRealStock = (tok: string) =>
    protectedRealStocks.has(tok) || (isTw && /^\d{4,6}[A-Z]?$/.test(tok))

  const handleSearchJump = () => {
    const raw = customSearch.trim().toUpperCase()
    if (!raw) return
    const explicitEtf = raw.startsWith('$')
    const clean = explicitEtf ? raw.slice(1).trim() : raw
    if (!clean) return

    const exactEtfByTicker = customEtfs.find((e) => e.ticker.toUpperCase() === clean)
    const exactEtfByName = customEtfs.find((e) => e.name.trim().toUpperCase() === clean)

    // 1) Explicit `$TICKER` always targets Custom ETFs (never falls through to invalid stock)
    if (explicitEtf) {
      const target =
        exactEtfByTicker ||
        exactEtfByName ||
        (pickerCustomEtfs.length === 1 ? pickerCustomEtfs[0] : null)
      if (target) {
        onSelectCustomEtf?.(target.id, target.ticker)
        setCustomSearch('')
        setPickerOpen(false)
      } else if (pickerCustomEtfs.length > 1) {
        onNotify(`找到 ${pickerCustomEtfs.length} 檔符合「${raw}」的自組 ETF，請從下方清單點選`)
      } else {
        onNotify(`找不到符合「${raw}」的自組 ETF`)
      }
      return
    }

    // 2) Exact Custom ETF ticker or name wins unless it collides with a protected real stock
    if (exactEtfByTicker && !isProtectedRealStock(clean)) {
      onSelectCustomEtf?.(exactEtfByTicker.id, exactEtfByTicker.ticker)
      setCustomSearch('')
      setPickerOpen(false)
      return
    }
    if (exactEtfByName && !isProtectedRealStock(clean)) {
      onSelectCustomEtf?.(exactEtfByName.id, exactEtfByName.ticker)
      setCustomSearch('')
      setPickerOpen(false)
      return
    }

    // 3) Valid stock ticker for this market (protected real stocks & non-ETF tickers ALWAYS open as stocks!)
    if (isValidMarketStockToken(clean)) {
      onSelectCustomEtf?.(null)
      onSymbolChange(clean)
      setCustomSearch('')
      setPickerOpen(false)
      return
    }

    // 4) Non-stock-token query (e.g. Chinese partial name "半導體" or "台積電")
    if (pickerCustomEtfs.length === 1 && pickerStocks.length === 0) {
      onSelectCustomEtf?.(pickerCustomEtfs[0].id, pickerCustomEtfs[0].ticker)
      setCustomSearch('')
      setPickerOpen(false)
      return
    }
    if (pickerStocks.length === 1 && pickerCustomEtfs.length === 0 && remoteExtraMatches.length === 0) {
      onSelectCustomEtf?.(null)
      onSymbolChange(pickerStocks[0].symbol)
      setCustomSearch('')
      setPickerOpen(false)
      return
    }
    if (remoteExtraMatches.length === 1 && pickerStocks.length === 0 && pickerCustomEtfs.length === 0) {
      onSelectCustomEtf?.(null)
      onSymbolChange(remoteExtraMatches[0].symbol)
      setCustomSearch('')
      setPickerOpen(false)
      return
    }
    const totalMatches = pickerCustomEtfs.length + pickerStocks.length + remoteExtraMatches.length
    if (totalMatches > 1) {
      onNotify(`找到 ${totalMatches} 筆符合「${clean}」的標的，請從下方清單點選`)
      return
    }
    onNotify(
      isTw
        ? `「${clean}」非有效台股代號；請輸入台股數字代號，或從下拉清單點選自組 ETF`
        : `「${clean}」非有效美股代號；請輸入英數代號，或從下拉清單點選自組 ETF`
    )
  }

  const recon = dashboard.reconciliation
  const {
    reconCashDiff, hasCashSurplusOnly, showCashDeficitDetails, showReconMismatchBanner,
    showPendingBanner, isFallbackActive, indicator, message: reconMessage,
  } = reconcileStatus(recon, isPaperAccount)

  return (
    <div className="flex min-w-0 max-w-full flex-col gap-1 bg-[#08090B]">
      {reviewConflict && (
        <div role="alert" className="flex items-center justify-between gap-2 border-b border-amber-500/45 bg-amber-500/15 px-3.5 py-2 text-xs text-amber-100">
          <span>{reviewConflict}</span>
          <button type="button" onClick={() => setReviewConflict('')} aria-label="關閉人工核對提醒" className="shrink-0 p-1">
            <X className="h-4 w-4" />
          </button>
        </div>
      )}
      {/* ---------- 0a. Paper Demo Bots Warning when switched to Live/Sim Broker ---------- */}
      {dashboard.reconciliation?.paper_demo_warning && (
        <div className="flex flex-wrap items-center gap-2 border-b border-amber-500/45 bg-amber-500/15 px-3.5 py-2 text-xs text-amber-200">
          <AlertTriangle className="h-4 w-4 shrink-0 text-amber-400" />
          <span className="font-bold text-amber-300">{isLiveAccount(acctId) ? '實盤切換防呆提醒：' : '券商帳號防呆提醒：'}</span>
          <span>{orderNotice(dashboard.reconciliation.paper_demo_warning)}</span>
        </div>
      )}

      {/* ---------- 0. Broker Account / Position / Cash Reconciliation Mismatch Banner ---------- */}
      {showReconMismatchBanner && recon && (
        <div className="flex flex-wrap items-center justify-between gap-2.5 border-b border-[#F23645]/45 bg-[#F23645]/15 px-3.5 py-2.5 text-xs text-[#EAECEF]">
          <div className="flex flex-wrap items-center gap-2">
            <AlertTriangle className="h-4 w-4 shrink-0 text-[#F23645]" />
            <span className="font-bold text-[#F23645]">券商 API 對帳差異警示</span>
            <span className="text-[#EAECEF]">{reconMessage}</span>
            {recon.mismatches?.length > 0 && (
              <span className="font-mono-num text-[11px] text-amber-200">
                {recon.mismatches
                  .map(
                    (m) =>
                      `${m.symbol}: 本機${m.local_shares}股 vs 券商${m.broker_shares}股`
                  )
                  .join('｜')}
              </span>
            )}
            {showCashDeficitDetails && recon.cash && (
                <span className="font-mono-num text-[11px] text-amber-200">
                  資金：券商 {fmtMoney(recon.cash.effective_broker_cash_usd ?? recon.cash.broker_total_cash_usd ?? 0, ccy)}{' '}
                  vs 本機預期 {fmtMoney(recon.cash.local_expected_broker_usd, ccy)}{' '}
                  （
                  {fmtSignedMoney(
                    recon.cash.adjusted_diff_usd ??
                      recon.cash.diff_usd,
                    ccy
                  )}
                  ）
                </span>
              )}
          </div>
          <div className="flex shrink-0 flex-wrap items-center gap-2">
            {showCashDeficitDetails && isLiveAccount(acctId) && (
              <button
                type="button"
                onClick={() => setDeficitAckOpen(true)}
                className="inline-flex items-center gap-1 rounded-md bg-[#F96A24] px-2.5 py-1 text-[11px] font-bold text-white hover:bg-[#FF7A38]"
              >
                填寫原因並解除警示
              </button>
            )}
            {showCashDeficitDetails && (
              <button
                type="button"
                disabled={applyingCashSync}
                onClick={() => void handleApplyCashSync(false)}
                className="inline-flex items-center gap-1 rounded-md bg-[#2B2F36] px-2.5 py-1 text-[11px] font-semibold text-white hover:bg-[#363B44] disabled:opacity-50"
              >
                套用券商資金餘額
              </button>
            )}
            {shouldShowTwT0ConfirmAction(isTw, recon.cash) && (
              <button
                type="button"
                disabled={applyingCashSync}
                onClick={() => void handleApplyCashSync(true)}
                className="inline-flex items-center gap-1 rounded-md bg-amber-500/25 px-2.5 py-1 text-[11px] font-semibold text-amber-200 hover:bg-amber-500/40 disabled:opacity-50"
              >
                確認今日交割已完成並套用
              </button>
            )}
            <button
              type="button"
              disabled={syncingBroker}
              onClick={handleManualBrokerSync}
              className="inline-flex items-center gap-1 rounded-md bg-[#22252C] px-2.5 py-1 text-[11px] font-semibold text-white hover:bg-[#2B2F36] disabled:opacity-50"
            >
              <RefreshCw className={`h-3 w-3 ${syncingBroker ? 'animate-spin' : ''}`} />
              立即同步對帳
            </button>
          </div>
        </div>
      )}

      {/* ---------- 0b. Unverified Settlement Advisory Banner ---------- */}
      {showPendingBanner && (
        <div className="flex flex-wrap items-center justify-between gap-2.5 border-b border-amber-500/45 bg-amber-500/15 px-3.5 py-2 text-xs text-amber-100">
          <div className="flex flex-wrap items-center gap-2">
            <AlertTriangle className="h-4 w-4 shrink-0 text-amber-400" />
            <span>{reconMessage}</span>
          </div>
          <button
            type="button"
            disabled={syncingBroker}
            onClick={handleManualBrokerSync}
            className="inline-flex items-center gap-1 rounded-md bg-amber-500/20 px-2.5 py-1 text-[11px] font-semibold text-amber-200 hover:bg-amber-500/30 disabled:opacity-50"
          >
            <RefreshCw className={`h-3 w-3 ${syncingBroker ? 'animate-spin' : ''}`} />
            立即重試對帳
          </button>
        </div>
      )}

      {/* ---------- 1 & 2. Pionex Pro Customizable Docking Split-Pane Workspace ---------- */}
      <TerminalWorkspaceLayout
        config={workspaceConfig}
        onUpdateConfig={updateWorkspaceConfig}
        topTickerBar={
          <div className="relative flex flex-wrap items-center justify-between gap-x-5 gap-y-2 bg-[#121316] px-3.5 py-2.5">
            <div className="flex items-center gap-4">
              {/* Symbol Switcher Button + Inline Star + Screener Trigger */}
              <div ref={pickerRef} className="relative flex items-center gap-1.5">
                <button
                  type="button"
                  onClick={() => setPickerOpen((v) => !v)}
                  className="flex items-center gap-2 rounded-lg bg-[#1B1D22] px-2.5 py-1.5 transition hover:bg-[#252830]"
                >
                  <span
                    className={`flex h-6 w-6 items-center justify-center rounded-full font-mono-num text-[10px] font-bold ${
                      activeCustomEtf
                        ? 'bg-violet-500/25 text-violet-300'
                        : 'bg-[#F96A24]/20 text-[#F96A24]'
                    }`}
                  >
                    {activeDisplayTicker.slice(0, 2)}
                  </span>
                  <div className="text-left">
                    <div className="flex items-center gap-1.5 font-mono-num text-sm font-bold text-white">
                      {activeDisplayTicker}/{ccy}
                      {activeCustomEtf && (
                        <span className="rounded bg-violet-500/20 px-1.5 py-0.5 text-[9px] font-bold text-violet-300">
                          自組ETF
                        </span>
                      )}
                      <ChevronDown className="h-3.5 w-3.5 text-[#848E9C]" />
                    </div>
                    <div className="text-[10px] text-[#848E9C]">
                      {activeCustomEtf
                        ? `${activeCustomEtf.name} · ${activeCustomEtf.constituents.length} 檔成分股`
                        : activeWatchItem?.theme || (isTw ? '台股現貨 / TWSE · TPEx' : acctId === 'ibkr' ? '美股現貨 / IBKR' : isPaperAccount ? '美股現貨 / 紙上模擬' : '美股現貨 / 複委託')}
                    </div>
                  </div>
                </button>

                {activeCustomEtf && (
                  <div className="flex items-center gap-1">
                    {onManageCustomETF && (
                      <button
                        type="button"
                        onClick={() => onManageCustomETF(activeCustomEtf.id)}
                        title={`編輯自組 ETF $${activeCustomEtf.ticker}`}
                        className="flex h-9 w-9 items-center justify-center rounded-lg border border-[#252830] bg-[#1B1D22] text-[#B7BDC6] transition hover:border-violet-400/50 hover:text-white"
                      >
                        <Edit3 className="h-4 w-4" />
                      </button>
                    )}
                    {onDeleteCustomETF && (
                      <button
                        type="button"
                        disabled={deletingCustomEtfId === activeCustomEtf.id}
                        onClick={() => void onDeleteCustomETF(activeCustomEtf.id)}
                        title={`刪除自組 ETF $${activeCustomEtf.ticker}`}
                        className="flex h-9 w-9 items-center justify-center rounded-lg border border-[#252830] bg-[#1B1D22] text-[#848E9C] transition hover:border-[#F23645]/60 hover:bg-[#F23645]/15 hover:text-[#F23645] disabled:opacity-40"
                      >
                        <Trash2 className="h-4 w-4" />
                      </button>
                    )}
                  </div>
                )}

                {!activeCustomEtf && onToggleWatchlist && (
                  <button
                    type="button"
                    disabled={Boolean(starBusySyms[symbol.toUpperCase()])}
                    onClick={() =>
                      handleStarToggle({
                        symbol,
                        name_zh: activeWatchItem?.name_zh,
                        category: activeWatchItem?.category,
                        inWatchlist: activeInWatchlist,
                      })
                    }
                    title={activeInWatchlist ? '移出同市場自選清單' : '加入同市場自選清單（自動訂閱報價）'}
                    className={`flex h-9 w-9 items-center justify-center rounded-lg border transition disabled:opacity-50 ${
                      activeInWatchlist
                        ? 'border-amber-400/40 bg-amber-500/15 text-amber-400 hover:bg-amber-500/25'
                        : 'border-[#252830] bg-[#1B1D22] text-[#848E9C] hover:border-amber-400/35 hover:text-amber-300'
                    }`}
                  >
                    <Star className={`h-4 w-4 ${activeInWatchlist ? 'fill-amber-400' : ''}`} />
                  </button>
                )}

                {onOpenScreener && (
                  <button
                    type="button"
                    onClick={() => {
                      setPickerOpen(false)
                      onOpenScreener()
                    }}
                    title="開啟產業分類與財報選股中心"
                    className="inline-flex h-9 items-center gap-1 rounded-lg border border-[#F96A24]/35 bg-[#F96A24]/10 px-2.5 text-[11px] font-semibold text-[#F96A24] transition hover:bg-[#F96A24]/20"
                  >
                    <Filter className="h-3.5 w-3.5" />
                    <span className="hidden sm:inline">選股</span>
                  </button>
                )}

                {/* Dropdown Ticker Picker (Regular Stocks + Full-Market Search + Custom ETFs) */}
                {pickerOpen && (
                  <div className="absolute left-0 top-full z-40 mt-1.5 w-[21rem] sm:w-96 rounded-xl border border-[#2B2F36] bg-[#16181D] p-2.5 shadow-2xl">
                    <div className="mb-2 flex gap-1.5">
                      <div className="relative flex-1">
                        <Search className="pointer-events-none absolute left-2.5 top-1/2 h-3.5 w-3.5 -translate-y-1/2 text-[#5E6673]" />
                        <input
                          type="text"
                          value={customSearch}
                          onChange={(e) => setCustomSearch(e.target.value)}
                          onKeyDown={(e) => e.key === 'Enter' && handleSearchJump()}
                          placeholder={
                            isTw
                              ? '搜尋台股代號／中文名（全市場）或自組ETF'
                              : '搜尋美股代號／名稱（全市場）或自組ETF'
                          }
                          className="w-full rounded-lg border border-[#2B2F36] bg-[#0E1013] py-1.5 pl-8 pr-2 text-xs text-white focus:border-[#F96A24] focus:outline-none"
                        />
                      </div>
                      <button
                        type="button"
                        onClick={handleSearchJump}
                        className="rounded-lg bg-[#F96A24] px-2.5 text-xs font-bold text-white"
                      >
                        切換
                      </button>
                    </div>
                    <div className="max-h-72 space-y-0.5 overflow-y-auto">
                      {cleanSearchToken &&
                        !cleanSearchRaw.startsWith('$') &&
                        isValidMarketStockToken(cleanSearchToken) &&
                        !regularWatchlist.some((w) => w.symbol === cleanSearchToken) && (
                          <button
                            type="button"
                            onClick={() => {
                              onSelectCustomEtf?.(null)
                              onSymbolChange(cleanSearchToken)
                              setPickerOpen(false)
                              setCustomSearch('')
                            }}
                            className="mb-1 flex w-full items-center justify-between rounded-lg border border-[#F96A24]/35 bg-[#F96A24]/10 px-2 py-1.5 text-xs font-semibold text-[#F96A24] hover:bg-[#F96A24]/20"
                          >
                            <span>直接前往個股 {cleanSearchToken}</span>
                            <span className="text-[10px]">看K線 / 下單 →</span>
                          </button>
                        )}
                      {pickerCustomEtfs.length > 0 && (
                        <>
                          <div className="px-2 pb-1 pt-0.5 text-[10px] font-semibold text-violet-300">
                            我的自組 ETF ({pickerCustomEtfs.length})
                          </div>
                          {pickerCustomEtfs.map((etf) => {
                            const etfReady = etf.nav_verified !== false
                            return (
                              <div
                                key={`etf:${etf.id}`}
                                className={`flex w-full items-center gap-1 rounded-lg px-1.5 py-1 text-xs transition ${
                                  activeCustomEtf?.id === etf.id
                                    ? 'bg-violet-500/20 font-bold text-white'
                                    : 'text-[#EAECEF] hover:bg-[#1B1D22]'
                                }`}
                              >
                                <button
                                  type="button"
                                  onClick={() => {
                                    onSelectCustomEtf?.(etf.id, etf.ticker)
                                    setPickerOpen(false)
                                    setCustomSearch('')
                                  }}
                                  className="flex min-w-0 flex-1 items-center justify-between gap-2 px-0.5 py-0.5 text-left"
                                >
                                  <div className="min-w-0 truncate">
                                    <span className="font-mono-num font-bold text-white">
                                      {etf.ticker}
                                    </span>
                                    <span className="ml-1.5 rounded bg-violet-500/20 px-1 py-0.5 text-[9px] text-violet-300">
                                      自組ETF
                                    </span>
                                    <span className="ml-1.5 text-[10px] text-[#848E9C]">
                                      {etf.name.slice(0, 10)}
                                    </span>
                                  </div>
                                  <div className="shrink-0 font-mono-num text-right">
                                    {!etfReady ? (
                                      <span className="text-amber-300">—</span>
                                    ) : (
                                      <>
                                        <span className="text-[11px]">NAV {etf.virtual_nav.toFixed(2)}</span>
                                        <span className={`ml-2 text-[10px] ${colors.pnlText(etf.day_change_pct)}`}>
                                          {fmtSignedPct(etf.day_change_pct, 1)}
                                        </span>
                                      </>
                                    )}
                                  </div>
                                </button>
                                {onDeleteCustomETF && (
                                  <button
                                    type="button"
                                    disabled={deletingCustomEtfId === etf.id}
                                    title={`刪除自組 ETF $${etf.ticker}`}
                                    onClick={(e) => {
                                      e.stopPropagation()
                                      void onDeleteCustomETF(etf.id)
                                    }}
                                    className="flex h-6 w-6 shrink-0 items-center justify-center rounded text-[#848E9C] hover:bg-[#F23645]/20 hover:text-[#F23645] disabled:opacity-40"
                                  >
                                    <Trash2 className="h-3.5 w-3.5" />
                                  </button>
                                )}
                              </div>
                            )
                          })}
                          <div className="my-1 border-t border-[#22252C]" />
                        </>
                      )}
                      {pickerStocks.length > 0 && (
                        <div className="px-2 pb-1 pt-0.5 text-[10px] font-semibold text-[#848E9C]">
                          {isTw ? `我的台股自選 (${pickerStocks.length})` : `我的美股自選 (${pickerStocks.length})`}
                        </div>
                      )}
                      {pickerStocks.map((w) => (
                        <div
                          key={`stk:${w.symbol}`}
                          className={`flex w-full items-center gap-1 rounded-lg px-1.5 py-1 text-xs transition ${
                            !activeCustomEtf && w.symbol === symbol
                              ? 'bg-[#22252C] font-bold text-white'
                              : 'text-[#EAECEF] hover:bg-[#1B1D22]'
                          }`}
                        >
                          {onToggleWatchlist && (
                            <button
                              type="button"
                              disabled={Boolean(starBusySyms[w.symbol.toUpperCase()])}
                              onClick={(e) => {
                                e.stopPropagation()
                                handleStarToggle({
                                  symbol: w.symbol,
                                  name_zh: w.name_zh,
                                  category: w.category,
                                  inWatchlist: true,
                                })
                              }}
                              title="移出自選清單"
                              className="shrink-0 rounded p-1 text-amber-400 hover:bg-[#2B2F36] disabled:opacity-40"
                            >
                              <Star className="h-3.5 w-3.5 fill-amber-400" />
                            </button>
                          )}
                          <button
                            type="button"
                            onClick={() => {
                              onSelectCustomEtf?.(null)
                              onSymbolChange(w.symbol)
                              setPickerOpen(false)
                              setCustomSearch('')
                            }}
                            className="flex min-w-0 flex-1 items-center justify-between gap-2 px-0.5 py-0.5 text-left"
                          >
                            <div className="min-w-0 truncate">
                              <span className="font-mono-num">{w.symbol}</span>
                              <span className="ml-1.5 text-[10px] text-[#848E9C]">
                                {(w.name_zh || w.theme).slice(0, 12)}
                              </span>
                            </div>
                            <div className="shrink-0 font-mono-num text-right">
                              {!isPaperAccount && (w.quote_unavailable || w.source === 'snapshot') ? (
                                <span className="text-amber-300">—</span>
                              ) : (
                                <>
                                  <span>{fmtPrice(w.price, ccy)}</span>
                                  <span className={`ml-2 text-[10px] ${colors.pnlText(w.change_pct)}`}>
                                    {fmtSignedPct(w.change_pct, 1)}
                                  </span>
                                </>
                              )}
                            </div>
                          </button>
                        </div>
                      ))}

                      {pickerQuery && (remoteSearching || remoteExtraMatches.length > 0) && (
                        <>
                          <div className="my-1 border-t border-[#22252C]" />
                          <div className="flex items-center justify-between px-2 pb-1 pt-0.5 text-[10px] font-semibold text-amber-300">
                            <span>全市場符合搜尋 ({remoteExtraMatches.length})</span>
                            {remoteSearching && <span className="text-[#848E9C]">搜尋中…</span>}
                          </div>
                          {remoteExtraMatches.map((m) => (
                            <div
                              key={`rem:${m.symbol}`}
                              className="flex w-full items-center gap-1 rounded-lg px-1.5 py-1 text-xs text-[#EAECEF] transition hover:bg-[#1B1D22]"
                            >
                              {onToggleWatchlist && (
                                <button
                                  type="button"
                                  disabled={Boolean(starBusySyms[m.symbol.toUpperCase()])}
                                  onClick={(e) => {
                                    e.stopPropagation()
                                    handleStarToggle({
                                      symbol: m.symbol,
                                      name_zh: m.name,
                                      sector: m.sector,
                                      category: m.asset_type === 'etf' ? 'wide_grid' : 'core_stock',
                                      inWatchlist: false,
                                    })
                                  }}
                                  title="加入自選清單（自動訂閱報價）"
                                  className="shrink-0 rounded p-1 text-[#848E9C] hover:bg-[#2B2F36] hover:text-amber-300 disabled:opacity-40"
                                >
                                  <Star className="h-3.5 w-3.5" />
                                </button>
                              )}
                              <button
                                type="button"
                                onClick={() => {
                                  onSelectCustomEtf?.(null)
                                  onSymbolChange(m.symbol)
                                  setPickerOpen(false)
                                  setCustomSearch('')
                                }}
                                className="flex min-w-0 flex-1 items-center justify-between gap-2 px-0.5 py-0.5 text-left"
                              >
                                <div className="min-w-0 truncate">
                                  <span className="font-mono-num font-bold text-white">{m.symbol}</span>
                                  <span className="ml-1.5 text-[10px] text-[#B7BDC6]">
                                    {m.name.slice(0, 10)}
                                  </span>
                                  <span className="ml-1 rounded bg-[#22252C] px-1 py-0.5 text-[9px] text-[#848E9C]">
                                    {m.sector}
                                  </span>
                                </div>
                                <div className="shrink-0 font-mono-num text-right">
                                  {m.price != null ? (
                                    <>
                                      <span>{fmtPrice(m.price, ccy)}</span>
                                      {m.change_pct != null && (
                                        <span className={`ml-1.5 text-[10px] ${colors.pnlText(m.change_pct)}`}>
                                          {fmtSignedPct(m.change_pct, 1)}
                                        </span>
                                      )}
                                    </>
                                  ) : (
                                    <span className="text-[#848E9C]">—</span>
                                  )}
                                </div>
                              </button>
                            </div>
                          ))}
                        </>
                      )}
                    </div>

                    {onOpenScreener && (
                      <div className="mt-2 border-t border-[#22252C] pt-2">
                        <button
                          type="button"
                          onClick={() => {
                            setPickerOpen(false)
                            onOpenScreener()
                          }}
                          className="flex w-full items-center justify-center gap-1.5 rounded-lg border border-[#F96A24]/35 bg-[#F96A24]/10 py-1.5 text-xs font-semibold text-[#F96A24] transition hover:bg-[#F96A24]/20"
                        >
                          <Filter className="h-3.5 w-3.5" />
                          開啟產業分類與財報選股中心 →
                        </button>
                      </div>
                    )}
                  </div>
                )}
              </div>

              {/* Big Live Price (or NAV for Custom ETF) */}
              <div>
                <div className="flex items-baseline gap-2">
                  <span
                    className={`font-mono-num text-lg font-bold leading-tight ${
                      priceReady && (!activeCustomEtf || etfNavVerified)
                        ? colors.pnlText(changePct)
                        : 'text-amber-300'
                    }`}
                  >
                    {!priceReady
                      ? '—'
                      : activeCustomEtf
                      ? `NAV ${currentPrice.toFixed(2)}`
                      : fmtPrice(currentPrice, ccy)}
                  </span>
                  {activeCustomEtf && !etfNavVerified && (
                    <span
                      title={orderNotice(activeCustomEtf.nav_unverified_reason, undefined, '淨值尚未完成報價或拆合股驗證，請稍後重查。')}
                      className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-bold text-amber-300"
                    >
                      未驗證
                    </span>
                  )}
                  {!activeCustomEtf &&
                    usableMatchedQuote?.extended_price &&
                    usableMatchedQuote.extended_price > 0 &&
                    usableMatchedQuote.extended_session && (
                    <span className="rounded bg-amber-500/15 px-1.5 py-0.5 font-mono-num text-[10px] font-semibold text-amber-300">
                      {usableMatchedQuote.extended_session === 'pre' ? '盤前' : '盤後'}{' '}
                      {fmtPrice(usableMatchedQuote.extended_price, ccy)}{' '}
                      {usableMatchedQuote.extended_change_pct !== undefined &&
                      usableMatchedQuote.extended_change_pct !== null
                        ? fmtSignedPct(usableMatchedQuote.extended_change_pct, 2)
                        : ''}
                    </span>
                  )}
                </div>
                <div className="font-mono-num text-[11px] text-[#848E9C]">
                  {activeCustomEtf
                    ? priceReady && etfNavVerified
                      ? `基期 100 · 累計 ${fmtSignedPct(activeCustomEtf.nav_return_pct)}`
                      : '暫維持基準（待報價驗證）'
                    : priceReady
                    ? `≈ ${fmtAltMoney(currentPrice, ccy, fxRate)}`
                    : '無即時報價'}
                </div>
              </div>
            </div>

            {/* Inline Market Stats (Exact Pionex header stats) */}
            <div className="flex flex-wrap items-center gap-x-5 gap-y-1 font-mono-num text-[11px]">
              <div>
                <div className="text-[10px] text-[#848E9C]">今日漲跌</div>
                <div
                  className={`font-semibold ${
                    priceReady && (!activeCustomEtf || etfNavVerified)
                      ? colors.pnlText(changePct)
                      : 'text-[#848E9C]'
                  }`}
                >
                  {priceReady && (!activeCustomEtf || etfNavVerified) ? fmtSignedPct(changePct) : '—'}
                </div>
              </div>
              <div>
                <div className="text-[10px] text-[#848E9C]">52W 最高</div>
                <div className="text-[#EAECEF]">
                  {priceReady && high52w > 0
                    ? activeCustomEtf
                      ? high52w.toFixed(2)
                      : fmtPrice(high52w, ccy)
                    : '—'}
                </div>
              </div>
              <div>
                <div className="text-[10px] text-[#848E9C]">52W 最低</div>
                <div className="text-[#EAECEF]">
                  {priceReady && low52w > 0
                    ? activeCustomEtf
                      ? low52w.toFixed(2)
                      : fmtPrice(low52w, ccy)
                    : '—'}
                </div>
              </div>
              <div>
                <div className="text-[10px] text-[#848E9C]">距高點回檔</div>
                <div className="font-semibold text-[#F96A24]">
                  {priceReady && high52w > 0 ? `${drawdownPct.toFixed(1)}%` : '—'}
                </div>
              </div>
              <div className="hidden sm:block">
                {activeCustomEtf ? (
                  <>
                    <div className="text-[10px] text-[#848E9C]">本 ETF 持倉 / 偏離</div>
                    <div className="text-[#EAECEF]">
                      {activeCustomEtf.market_value_usd > 0
                        ? `${fmtMoney(activeCustomEtf.market_value_usd, ccy, 0)} · 偏離 ${activeCustomEtf.max_abs_drift_pct.toFixed(1)}%`
                        : `尚未建倉 · ${activeCustomEtf.constituents.length} 檔成分股`}
                    </div>
                  </>
                ) : isTw && isPaperAccount ? (
                  <>
                    <div className="text-[10px] text-[#848E9C]">行情來源</div>
                    <div className="text-[#EAECEF]">免費行情（本機模擬撮合）</div>
                  </>
                ) : isTw ? (
                  <>
                    <div className="text-[10px] text-[#848E9C]">永豐即時訂閱</div>
                    <div className="text-[#EAECEF]">
                      {dashboard.broker.subscribed_count ?? 0}/{dashboard.broker.subscription_limit ?? 150} 檔
                      {dashboard.broker.usage_bytes != null &&
                      dashboard.broker.usage_limit_bytes != null &&
                      dashboard.broker.usage_limit_bytes > 0
                        ? ` · 流量 ${((dashboard.broker.usage_bytes / dashboard.broker.usage_limit_bytes) * 100).toFixed(1)}%`
                        : ''}
                    </div>
                    {dashboard.broker.connected && dashboard.broker.snapshot_requests != null && (
                      <div
                        className="text-[10px] text-[#848E9C]"
                        title="推播優先：瀏覽自選股與 K 線改用免費行情，只有實際交易檢核才主動向永豐要快照"
                      >
                        主動快照 {dashboard.broker.snapshot_requests} 次 · 免費行情 {dashboard.broker.free_quote_requests ?? 0} 次
                        {dashboard.broker.quote_quiet_mode ? ' · 休市降頻' : ''}
                      </div>
                    )}
                  </>
                ) : (
                  <>
                    <div className="text-[10px] text-[#848E9C]">{acctId === 'ibkr' ? '本月成交額' : `永豐月額度 (${fmtMoney(dashboard.summary.monthly_fee_cap_usd, 'USD', 0)})`}</div>
                    <div className="text-[#EAECEF]">
                      {dashboard.summary.monthly_quota_pct}% ({fmtMoney(dashboard.summary.monthly_traded_volume_usd, 'USD', 0)})
                    </div>
                  </>
                )}
              </div>
            </div>
          </div>
        }
        chartPanel={
            <div className="flex h-full min-h-0 min-w-0 flex-col overflow-hidden bg-[#121316]">
              {activeCustomEtf ? (
                <>
                  {/* Mobile Collapse Bar for Custom ETF Chart */}
                  <div className="flex items-center justify-between border-b border-[#22252C] px-3 py-1.5 text-[11px] lg:hidden">
                    <span className="font-semibold text-white">
                      {activeCustomEtf.ticker} 合成 K 線與成分股切換
                    </span>
                    <button
                      type="button"
                      onClick={() => setMobileChartOpen((v) => !v)}
                      className="inline-flex items-center gap-0.5 text-[10px] text-[#848E9C]"
                    >
                      {mobileChartOpen ? (
                        <>
                          收合K線 <ChevronUp className="h-3.5 w-3.5" />
                        </>
                      ) : (
                        <>
                          展開K線 <ChevronDown className="h-3.5 w-3.5" />
                        </>
                      )}
                    </button>
                  </div>
                  <div className={`${mobileChartOpen ? 'block' : 'hidden lg:block'} flex-1`}>
                    <CustomETFChart
                      etf={activeCustomEtf}
                      accountId={acctId}
                      colorScheme={colorScheme}
                      height={335}
                      refreshToken={refreshKey}
                      embedded
                      onMetaLoaded={handleEtfMetaLoaded}
                      grid={etfGrid}
                      toolbarExtra={
                        activeBotForSymbol && (
                          <button
                            type="button"
                            onClick={() => onSelectBotDetail(activeBotForSymbol)}
                            className="inline-flex items-center gap-1 rounded bg-[#1B1D22] px-2 py-0.5 text-[10px] font-medium text-[#F96A24] hover:bg-[#252830]"
                          >
                            <Sliders className="h-3 w-3" /> {isPaperAccount ? '沙盒 / 詳情' : '詳情'}
                          </button>
                        )
                      }
                    />
                  </div>
                </>
              ) : (
                <>
                  {/* Chart Toolbar */}
                  <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#22252C] px-3 py-1.5 text-[11px]">
                    <div className="flex min-w-0 flex-wrap items-center gap-1">
                      <span className="mr-1 font-semibold text-white">圖表</span>
                      {KBAR_RANGE_OPTIONS.map((opt) => (
                        <button
                          key={opt.key}
                          type="button"
                          onClick={() => {
                            if (opt.key !== range) {
                              setLoadingBars(true)
                              setRange(opt.key)
                            }
                          }}
                          className={`rounded px-1.5 py-0.5 font-medium transition sm:px-2 ${
                            range === opt.key
                              ? 'bg-[#22252C] text-[#F96A24]'
                              : 'text-[#848E9C] hover:text-white'
                          }`}
                        >
                          {opt.label}
                        </button>
                      ))}
                    </div>

                    <div className="flex items-center gap-3">
                      {latestBar && (
                        <div className="hidden items-center gap-2 font-mono-num text-[10px] text-[#848E9C] xl:flex">
                          <span>開 {latestBar.open.toFixed(2)}</span>
                          <span>高 {latestBar.high.toFixed(2)}</span>
                          <span>低 {latestBar.low.toFixed(2)}</span>
                          <span className={colors.pnlText(changePct)}>
                            收 {latestBar.close.toFixed(2)}
                          </span>
                        </div>
                      )}
                      {heldManualForSymbol && onOpenProtection && (
                        <button
                          type="button"
                          onClick={() => onOpenProtection(heldManualForSymbol.symbol)}
                          className={`inline-flex items-center gap-1 rounded px-2 py-0.5 text-[10px] font-semibold transition ${
                            activeProtectionSummary.badgeText
                              ? 'border border-emerald-500/40 bg-emerald-500/15 text-emerald-300 hover:bg-emerald-500/25'
                              : 'bg-[#1B1D22] text-[#F96A24] hover:bg-[#252830]'
                          }`}
                          title="設定持倉止盈止損（支援分批與移動追蹤）"
                        >
                          <Shield className="h-3 w-3" />
                          {activeProtectionSummary.badgeText
                            ? `止盈止損 (${activeProtectionSummary.badgeText})`
                            : '設止盈止損'}
                        </button>
                      )}
                      {activeBotForSymbol && (
                        <button
                          type="button"
                          onClick={() => onSelectBotDetail(activeBotForSymbol)}
                          className="inline-flex items-center gap-1 rounded bg-[#1B1D22] px-2 py-0.5 text-[10px] font-medium text-[#F96A24] hover:bg-[#252830]"
                        >
                          <Sliders className="h-3 w-3" /> {isPaperAccount ? '沙盒 / 詳情' : '詳情'}
                        </button>
                      )}
                      <button
                        type="button"
                        onClick={() => setMobileChartOpen((v) => !v)}
                        className="inline-flex items-center gap-0.5 text-[10px] text-[#848E9C] lg:hidden"
                      >
                        {mobileChartOpen ? (
                          <>
                            收合K線 <ChevronUp className="h-3.5 w-3.5" />
                          </>
                        ) : (
                          <>
                            展開K線 <ChevronDown className="h-3.5 w-3.5" />
                          </>
                        )}
                      </button>
                    </div>
                  </div>

                  {/* TradingView K-Line + Volume Chart */}
                  <div className={`${mobileChartOpen ? 'flex min-h-0 flex-1 flex-col' : 'hidden lg:flex lg:min-h-0 lg:flex-1 lg:flex-col'}`}>
                    <GridChart
                      bars={bars}
                      livePrice={canLiveStitchBar ? currentPrice : null}
                      liveStitchDate={liveStitchDate}
                      loading={loadingBars}
                      colorScheme={colorScheme}
                      tranches={chartTranches}
                      tpTiers={chartTpTiers}
                      protectionRules={activeProtectionPlan?.rules || []}
                      classicGridOverlay={effectiveClassicOverlay}
                      avgCost={chartAvgCost}
                      height={385}
                      fillHeight
                      drawingScopeKey={`${isTw ? 'TW' : 'US'}:${symbol}`}
                      onPrefillLimitPrice={(price, side) => {
                        onRightModeChange('spot')
                        spotPrefillSeqRef.current += 1
                        setSpotPrefill({ seq: spotPrefillSeqRef.current, symbol, limitPrice: price, action: side })
                        onNotify(`已帶入${side === 'BUY' ? '限價買進' : '限價賣出'} ${fmtPrice(price, ccy)}`)
                      }}
                      onPrefillProtectionPrice={
                        heldManualForSymbol && onOpenProtection
                          ? (price) => {
                              onOpenProtection(heldManualForSymbol.symbol)
                              onNotify(`已開啟 ${heldManualForSymbol.symbol} 止盈止損（參考畫線價 ${fmtPrice(price, ccy)}）`)
                            }
                          : undefined
                      }
                      sourceBadge={
                        bars.length > 0
                          ? [
                              kbarSourceBadge(kbarMeta?.source, kbarMeta?.history),
                              kbarStartLabel(kbarMeta?.history?.start_date ?? bars[0]?.time),
                            ]
                              .filter(Boolean)
                              .join(' · ')
                          : undefined
                      }
                    />
                  </div>
                </>
              )}

              {/* Exact Pionex Bottom Quick-Switch Watchlist Strip (Custom ETFs + Regular Stocks) */}
              <div className="flex items-center gap-1.5 overflow-x-auto border-t border-[#22252C] bg-[#0E1013] px-3 py-1.5">
                {customEtfs.map((etf) => {
                  const isActive = activeCustomEtf?.id === etf.id
                  const etfReady = etf.nav_verified !== false
                  return (
                    <button
                      key={`etf:${etf.id}`}
                      type="button"
                      onClick={() => onSelectCustomEtf?.(etf.id, etf.ticker)}
                      className={`flex shrink-0 items-center gap-1.5 rounded px-2 py-1 font-mono-num text-[11px] transition ${
                        isActive
                          ? 'bg-violet-500/25 font-bold text-white ring-1 ring-violet-400/50'
                          : 'text-[#EAECEF] hover:bg-[#16181D] hover:text-white'
                      }`}
                      title={`自組 ETF：${etf.name}`}
                    >
                      <span className="h-1.5 w-1.5 rounded-full bg-violet-400" />
                      <span>{etf.ticker}</span>
                      {!etfReady ? (
                        <span className="text-amber-300">—</span>
                      ) : (
                        <span className={colors.pnlText(etf.day_change_pct)}>
                          {fmtSignedPct(etf.day_change_pct, 1)}
                        </span>
                      )}
                    </button>
                  )
                })}
                {regularWatchlist
                  .filter((w) => w.category !== 'parking')
                  .map((w) => {
                    const isActive = !activeCustomEtf && w.symbol === symbol
                    return (
                      <button
                        key={`stk:${w.symbol}`}
                        type="button"
                        onClick={() => {
                          onSelectCustomEtf?.(null)
                          onSymbolChange(w.symbol)
                        }}
                        className={`flex shrink-0 items-center gap-1.5 rounded px-2 py-1 font-mono-num text-[11px] transition ${
                          isActive
                            ? 'bg-[#22252C] font-bold text-white'
                            : 'text-[#848E9C] hover:bg-[#16181D] hover:text-white'
                        }`}
                      >
                        <span>{w.symbol}</span>
                        {!isPaperAccount && (w.quote_unavailable || w.source === 'snapshot') ? (
                          <span className="text-amber-300">—</span>
                        ) : (
                          <span className={colors.pnlText(w.change_pct)}>
                            {fmtSignedPct(w.change_pct, 1)}
                          </span>
                        )}
                      </button>
                    )
                  })}
              </div>
            </div>
        }
        marketBookPanel={
            <div
              className={`h-full min-w-0 overflow-hidden ${
                activeCustomEtf ? 'flex flex-col' : 'block'
              }`}
            >
              {activeCustomEtf && rightMode === 'bot' && (
                <div className="grid grid-cols-2 gap-1 border-b border-[#22252C] bg-[#121316] p-1.5">
                  {(
                    [
                      ['ladder', '網格價位'],
                      ['constituents', '成分股'],
                    ] as const
                  ).map(([view, label]) => (
                    <button
                      key={view}
                      type="button"
                      onClick={() => setEtfMiddleView(view)}
                      className={`rounded py-1 text-[11px] font-semibold transition ${
                        etfMiddleView === view
                          ? 'bg-[#22252C] text-[#F96A24]'
                          : 'text-[#848E9C] hover:text-white'
                      }`}
                    >
                      {label}
                    </button>
                  ))}
                </div>
              )}
              <div className={activeCustomEtf ? 'min-h-0 flex-1' : 'h-full'}>
                {activeCustomEtf && (rightMode !== 'bot' || etfMiddleView === 'constituents') ? (
                  <CustomETFConstituentsPanel
                    etf={activeCustomEtf}
                    currency={ccy}
                    fxRate={fxRate}
                    colorScheme={colorScheme}
                    isPaperAccount={isPaperAccount}
                    onSelectConstituentStock={(sym) => {
                      onSelectCustomEtf?.(null)
                      onSymbolChange(sym)
                    }}
                    onManageEtf={onManageCustomETF}
                  />
                ) : !activeCustomEtf ? (
                  <MarketBookPanel
                    symbol={symbol}
                    accountId={acctId}
                    isTw={isTw}
                    currency={ccy}
                    fxRate={fxRate}
                    currentPrice={currentPrice}
                    priceReady={priceReady}
                    changePct={changePct}
                    colorScheme={colorScheme}
                    liveOrderBooks={liveOrderBooks}
                    activeBookFocus={activeBookFocus}
                    wsConnected={wsConnected}
                    isSimulatedOverride={Boolean(
                      dashboard.price_overrides &&
                        Object.prototype.hasOwnProperty.call(dashboard.price_overrides, symbol.toUpperCase())
                    )}
                    isMarketOpen={Boolean(
                      dashboard.market_session?.is_rth || dashboard.market_session?.is_preopen_auction
                    )}
                    onBookFocusReclaimed={onBookFocusReclaimed}
                    hasGridPreview={Boolean(activePreview || hasClassicPreview)}
                    onSelectPrice={(p, side) => {
                      onRightModeChange('spot')
                      spotPrefillSeqRef.current += 1
                      setSpotPrefill({ seq: spotPrefillSeqRef.current, symbol, limitPrice: p, action: side })
                    }}
                    gridDepthNode={
                      <GridDepthLadder
                        isTw={isTw}
                        symbol={activeDisplayTicker}
                        currentPrice={currentPrice}
                        priceReady={priceReady}
                        changePct={changePct}
                        currency={ccy}
                        fxRate={fxRate}
                        colorScheme={colorScheme}
                        tranches={chartTranches}
                        tpTiers={chartTpTiers}
                        classicGridBot={!hasClassicPreview && !activePreview && isSelectedBotClassic ? activeBotForSymbol : null}
                        classicGridPreview={hasClassicPreview ? classicPreviewOverlay : null}
                        headerExtra={
                          !hasClassicPreview && !activePreview && symbolBots.length > 1 ? (
                            <select
                              aria-label="切換顯示機器人"
                              data-testid="depth-bot-selector"
                              value={activeBotForSymbol?.id || ''}
                              onChange={(e) => setSelectedChartBotId(e.target.value || null)}
                              className="max-w-[110px] truncate rounded border border-[#2A2E39] bg-[#16181D] px-1.5 py-0.5 text-[10px] text-[#EAECEF] outline-none"
                            >
                              {symbolBots.map((b) => (
                                <option key={b.id} value={b.id}>
                                  {b.strategy_type === 'classic_grid' ? '[普通] ' : b.strategy_type === 'core_dca' ? '[核心] ' : '[寬網] '}
                                  {b.name}
                                </option>
                              ))}
                            </select>
                          ) : undefined
                        }
                        avgCost={chartAvgCost}
                        totalShares={activeBotForSymbol?.total_shares || 0}
                        isPreview={Boolean(activePreview || hasClassicPreview)}
                        approachAlertPct={dashboard.settings.approach_alert_pct ?? 2.5}
                        proximityStagePct={dashboard.settings.proximity_stage_pct ?? 0.8}
                        etfCostBasis={null}
                        onSelectPrice={(p, side) => {
                          onRightModeChange('spot')
                          spotPrefillSeqRef.current += 1
                          setSpotPrefill({ seq: spotPrefillSeqRef.current, symbol, limitPrice: p, action: side })
                        }}
                      />
                    }
                  />
                ) : (
                  <GridDepthLadder
                    isTw={isTw}
                    symbol={activeDisplayTicker}
                    currentPrice={currentPrice}
                    priceReady={priceReady}
                    changePct={changePct}
                    currency={ccy}
                    fxRate={fxRate}
                    colorScheme={colorScheme}
                    tranches={chartTranches}
                    tpTiers={chartTpTiers}
                    classicGridBot={!hasClassicPreview && !activePreview && isSelectedBotClassic ? activeBotForSymbol : null}
                    classicGridPreview={hasClassicPreview ? classicPreviewOverlay : null}
                    headerExtra={
                      !hasClassicPreview && !activePreview && symbolBots.length > 1 ? (
                        <select
                          aria-label="切換顯示機器人"
                          data-testid="depth-bot-selector"
                          value={activeBotForSymbol?.id || ''}
                          onChange={(e) => setSelectedChartBotId(e.target.value || null)}
                          className="max-w-[110px] truncate rounded border border-[#2A2E39] bg-[#16181D] px-1.5 py-0.5 text-[10px] text-[#EAECEF] outline-none"
                        >
                          {symbolBots.map((b) => (
                            <option key={b.id} value={b.id}>
                              {b.strategy_type === 'classic_grid' ? '[普通] ' : b.strategy_type === 'core_dca' ? '[核心] ' : '[寬網] '}
                              {b.name}
                            </option>
                          ))}
                        </select>
                      ) : undefined
                    }
                    avgCost={chartAvgCost}
                    totalShares={activeBotForSymbol?.total_shares || 0}
                    isPreview={Boolean(activePreview || hasClassicPreview)}
                    approachAlertPct={dashboard.settings.approach_alert_pct ?? 2.5}
                    proximityStagePct={dashboard.settings.proximity_stage_pct ?? 0.8}
                    etfCostBasis={
                      !activeCustomEtf
                        ? null
                        : activePreview
                        ? sumLegCost(activePreview.tranches[0]?.etf_legs)
                        : activeBotForSymbol?.total_cost_basis ?? 0
                    }
                    onSelectPrice={
                      // A NAV level cannot be used as a limit price, and the spot ticket only trades real stocks
                      activeCustomEtf
                        ? undefined
                        : (p, side) => {
                            onRightModeChange('spot')
                            spotPrefillSeqRef.current += 1
                            setSpotPrefill({ seq: spotPrefillSeqRef.current, symbol, limitPrice: p, action: side })
                          }
                    }
                  />
                )}
              </div>
            </div>
        }
        tradePanel={
        <div className="min-w-0">
          <RightTradePanel
            key={activeCustomEtf ? `etf:${activeCustomEtf.id}` : 'stock'}
            symbol={activeDisplayTicker}
            customEtfId={activeCustomEtfOnScreenId}
            etfManualPanel={
              activeCustomEtf && (
                <CustomETFTradePanel
                  etf={activeCustomEtf}
                  dashboard={dashboard}
                  colorScheme={colorScheme}
                  variant="terminal"
                  initialAction={
                    etfActionPrefill?.etfId === activeCustomEtf.id ? etfActionPrefill.action : undefined
                  }
                  initialActionSeq={
                    etfActionPrefill?.etfId === activeCustomEtf.id ? etfActionPrefill.seq : undefined
                  }
                  onActionPrefillApplied={handleEtfActionPrefillApplied}
                  showMainAccountFooter={true}
                  onRefresh={onRefresh}
                  onOpenWallet={onOpenWallet}
                  onOpenCashDeficitAck={isLiveAccount(acctId) ? () => setDeficitAckOpen(true) : undefined}
                  onManageEtf={onManageCustomETF}
                  onDeleteEtf={onDeleteCustomETF}
                  deletingEtf={deletingCustomEtfId === activeCustomEtf.id}
                  onNotify={onNotify}
                />
              )
            }
            currentPrice={currentPrice}
            priceReady={priceReady}
            fxRate={fxRate}
            mode={rightMode}
            onModeChange={onRightModeChange}
            initialSpotSeq={spotPrefill.symbol === symbol ? spotPrefill.seq : undefined}
            initialSpotSymbol={spotPrefill.symbol}
            initialSpotAction={spotPrefill.symbol === symbol ? spotPrefill.action : undefined}
            initialSpotQty={spotPrefill.symbol === symbol ? spotPrefill.qty : undefined}
            initialLimitPrice={spotPrefill.symbol === symbol ? spotPrefill.limitPrice : undefined}
            pools={dashboard.pools}
            totalHoldingsUsd={dashboard.summary.total_holdings_value_usd}
            totalUnrealizedPnlUsd={dashboard.summary.total_unrealized_pnl_usd}
            manualPositions={dashboard.manual_positions || []}
            killSwitch={dashboard.settings.kill_switch}
            colorScheme={colorScheme}
            brokerType={acctId}
            marketSession={dashboard.market_session}
            maxBuyGapChasePct={dashboard.settings.max_buy_gap_chase_pct ?? 2.0}
            maxSellGapDropPct={dashboard.settings.max_sell_gap_drop_pct ?? 2.0}
            stagedBuyReservedUsd={dashboard.summary.staged_buy_reserved_usd ?? 0}
            activeCompSig={activeCompSig}
            activeBotsReserveSig={activeBotsReserveSig}
            riskSettingsSig={riskSettingsSig}
            protectActiveBotReserve={dashboard.settings.protect_active_bot_reserve ?? true}
            openOrdersCount={dashboard.summary.open_orders_count ?? 0}
            effectiveFreeCashUsd={
              dashboard.anti_default_guard?.effective_free_cash_usd ??
              dashboard.summary.free_unencumbered_cash_usd ??
              0
            }
            cashBlockActive={Boolean(dashboard.anti_default_guard?.cash_block_active)}
            enforceRthInPaper={dashboard.settings.enforce_rth_in_paper ?? false}
            showMainAccountFooter={true}
            onPreviewUpdate={handlePreviewUpdate}
            onClassicGridOverlayChange={setClassicPreviewOverlay}
            onPrefillApplied={handleSpotPrefillApplied}
            onCompleted={onRefresh}
            onOpenWallet={onOpenWallet}
            onOpenCustomETF={onOpenCustomETF}
            onOpenCashDeficitAck={isLiveAccount(acctId) ? () => setDeficitAckOpen(true) : undefined}
            onNotify={onNotify}
          />
        </div>
        }
        bottomDockPanel={
      <div className="min-w-0 max-w-full bg-[#121316]">
        {/* Dock Tab Bar */}
        <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#22252C] px-3.5">
          <div className="flex items-center gap-4 overflow-x-auto">
            {(
              [
                ['bots', `機器人訂單 (${dashboard.bots.length})`],
                ['compensation', `開盤補償佇列 (${activeCompCount})`],
                [
                  'positions',
                  `現股／ETF 持倉 (${heldCustomEtfs.length + (dashboard.manual_positions || []).length})`,
                ],
                ['orders', `歷史委託 (${orders.length})`],
                ['ledger', `抽水流水帳 (${ledger.length})`],
              ] as const
            ).map(([k, lbl]) => {
              const active = dockTab === k
              const hasAlert =
                (k === 'compensation' && activeCompCount > 0) ||
                (k === 'orders' && (dashboard.summary.open_orders_count ?? 0) > 0)
              return (
                <button
                  key={k}
                  type="button"
                  onClick={() => setDockTab(k)}
                  className={`relative shrink-0 py-2.5 text-xs font-semibold transition ${
                    active ? 'text-white' : 'text-[#848E9C] hover:text-[#EAECEF]'
                  }`}
                >
                  <span className="flex items-center gap-1.5">
                    {lbl}
                    {hasAlert && (
                      <span className="h-1.5 w-1.5 rounded-full bg-[#F96A24]" />
                    )}
                  </span>
                  {active && (
                    <span className="absolute inset-x-0 bottom-0 h-0.5 rounded-full bg-[#F96A24]" />
                  )}
                </button>
              )
            })}
          </div>

          <label className="flex cursor-pointer items-center gap-1.5 py-2 text-[11px] text-[#848E9C]">
            <input
              type="checkbox"
              checked={onlyCurrentSymbol}
              onChange={(e) => setOnlyCurrentSymbol(e.target.checked)}
              className="accent-[#F96A24]"
            />
            只顯示 {activeDisplayTicker}
          </label>
        </div>

        {/* Dock Content Table */}
        <div className="min-h-[190px] overflow-x-auto p-3">
          {dockTab === 'bots' &&
            (filteredBots.length === 0 ? (
              <div className="py-10 text-center text-xs text-[#5E6673]">
                {activeCustomEtf
                  ? `目前 ${activeCustomEtf.ticker} 尚無機器人，請在右側「網格機器人」點選「創建」`
                  : '目前無運行中的機器人，請在右側「現貨機器人」點選「創建」'}
              </div>
            ) : (
              <table className="w-full min-w-[760px] text-left text-xs">
                <thead>
                  <tr className="border-b border-[#1E2128] text-[11px] text-[#848E9C]">
                    <th className="pb-2 font-normal">機器人名稱</th>
                    <th className="pb-2 font-normal">標的 / 狀態</th>
                    <th className="pb-2 text-right font-normal">總額度 / 持倉</th>
                    <th className="pb-2 text-right font-normal">持倉均價 / 現價</th>
                    <th className="pb-2 text-right font-normal">浮動損益</th>
                    <th className="pb-2 text-right font-normal">套利 / 已抽水</th>
                    <th className="pb-2 text-right font-normal">操作</th>
                  </tr>
                </thead>
                <tbody className="divide-y divide-[#1B1D22]">
                  {filteredBots.map((bot) => (
                    <tr key={bot.id} className="transition hover:bg-[#17191E]">
                      <td className="py-2.5">
                        <button
                          type="button"
                          onClick={() => {
                            if (bot.custom_etf_id) {
                              onSelectCustomEtf?.(bot.custom_etf_id, bot.symbol)
                            } else {
                              onSelectCustomEtf?.(null)
                              onSymbolChange(bot.symbol)
                            }
                            setSelectedChartBotId(bot.id)
                            onSelectBotDetail(bot)
                          }}
                          className="inline-flex items-center gap-1.5 font-semibold text-white hover:text-[#F96A24]"
                        >
                          <span
                            className={`rounded px-1 py-0.5 text-[9px] font-bold ${
                              bot.strategy_type === 'classic_grid'
                                ? 'bg-emerald-500/20 text-emerald-300'
                                : bot.strategy_type === 'core_dca'
                                ? 'bg-sky-500/20 text-sky-300'
                                : 'bg-amber-500/15 text-amber-300'
                            }`}
                          >
                            {bot.strategy_type === 'classic_grid'
                              ? '普通'
                              : bot.strategy_type === 'core_dca'
                              ? '核心'
                              : '寬網'}
                          </span>
                          <span>{bot.name}</span>
                        </button>
                        <div className="text-[10px] text-[#848E9C]">
                          {bot.strategy_type === 'classic_grid' && bot.classic_grid
                            ? `普通網格 · ${fmtPrice(bot.classic_grid.lower_price, ccy)}~${fmtPrice(bot.classic_grid.upper_price, ccy)} · ${bot.classic_grid.grid_count}格 · 套利 ${bot.classic_grid.completed_arbitrage_count} 次`
                            : `第 ${bot.cycle_count} 輪 · 抽水 ${bot.skim_ratio_pct}%`}
                        </div>
                      </td>
                      <td className="py-2.5">
                        <span className="font-mono-num font-bold text-white">{bot.symbol}</span>
                        {bot.custom_etf_id && (
                          <span className="ml-1.5">
                            <EtfBadge />
                          </span>
                        )}
                        <span className="ml-2 rounded bg-[#1B1D22] px-1.5 py-0.5 text-[10px] text-[#B7BDC6]">
                          {bot.status === 'holding'
                            ? '持倉中'
                            : bot.status === 'trailing'
                            ? '移動停利'
                            : bot.status === 'paused'
                            ? '已暫停'
                            : isTw ? waitingBuyLabel('TW') : '盯盤中'}
                        </span>
                        {bot.buy_paused && (
                          <span className="ml-1 rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] text-amber-300">
                            停止加碼
                          </span>
                        )}
                        {(bot.etf_gap_count ?? 0) > 0 && (
                          <span className="ml-1 rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] text-amber-300">
                            缺口補單 {bot.etf_gap_count} 檔
                          </span>
                        )}
                      </td>
                      <td className="py-2.5 text-right font-mono-num">
                        <div className="text-white">{fmtMoney(bot.budget_usd, ccy, 0)}</div>
                        <div className="text-[10px] text-[#848E9C]">
                          {bot.total_shares} 股 · {fmtMoney(bot.market_value_usd, ccy, 0)}
                        </div>
                      </td>
                      <td className="py-2.5 text-right font-mono-num">
                        <div className="text-sky-400">
                          {bot.avg_cost > 0 ? fmtBotPrice(bot, bot.avg_cost, ccy) : '—'}
                        </div>
                        <div className="text-[10px] text-[#848E9C]">
                          現價 {bot.current_price != null ? fmtBotPrice(bot, bot.current_price, ccy) : '—'}
                        </div>
                      </td>
                      <td className={`py-2.5 text-right font-mono-num font-semibold ${colors.pnlText(bot.unrealized_pnl_usd)}`}>
                        <div>{fmtSignedMoney(bot.unrealized_pnl_usd, ccy)}</div>
                        <div className="text-[10px]">{fmtSignedPct(bot.unrealized_pnl_pct)}</div>
                      </td>
                      <td className="py-2.5 text-right font-mono-num font-bold text-[#F96A24]">
                        {bot.strategy_type === 'classic_grid' && bot.classic_grid ? (
                          <div>
                            <div className="text-emerald-400">
                              {fmtMoney(bot.classic_grid.realized_grid_profit_usd, ccy)}
                            </div>
                            <div className="text-[10px] font-normal text-[#848E9C]">
                              可提 {fmtMoney(bot.classic_grid.withdrawable_grid_profit_usd ?? Math.max(0, bot.classic_grid.realized_grid_profit_usd - bot.classic_grid.extracted_profit_usd), ccy)}
                            </div>
                          </div>
                        ) : (
                          fmtMoney(bot.skimmed_profit_usd, ccy)
                        )}
                      </td>
                      <td className="py-2.5 text-right">
                        <div className="inline-flex items-center gap-1.5">
                          {bot.strategy_type === 'classic_grid' && bot.classic_grid && (
                            <button
                              type="button"
                              data-testid={`extract-profit-btn-${bot.id}`}
                              onClick={() => setExtractModalBot(bot)}
                              className="inline-flex items-center gap-1 rounded bg-emerald-500/20 px-2 py-1 text-[10px] font-bold text-emerald-300 transition hover:bg-emerald-500 hover:text-slate-950"
                              title="提取已實現網格套利利潤至可安全轉出池"
                            >
                              <ArrowDownToLine className="h-3 w-3" /> 提取套利
                            </button>
                          )}
                          <button
                            type="button"
                            disabled={isBusyAction(bot.id)}
                            onClick={async () => {
                              if (rowActionInFlightRef.current.has(bot.id)) return
                              rowActionInFlightRef.current.add(bot.id)
                              const targetPaused = bot.status !== 'paused'
                              try {
                                const opts = getTogglePauseConfirm(bot, targetPaused, ccy, isPaperAccount)
                                if (opts && !(await dialog.confirm({ ...opts, message: orderNotice(opts.message) }))) return
                                setRowBusy(bot.id, true)
                                await api.toggleBot(bot.id, acctId, targetPaused)
                                onNotify(
                                  targetPaused
                                    ? `已暫停 ${bot.symbol} 機器人`
                                    : `已恢復 ${bot.symbol} 機器人運行`
                                )
                                await onRefresh().catch(() => onNotify('機器人狀態已切換，畫面尚未更新。請重新整理並核對掛單與圈存。'))
                              } catch (e) {
                                onNotify(orderErrorNotice(`${targetPaused ? '暫停' : '恢復'} ${bot.symbol} 機器人的結果`, e))
                              } finally {
                                setRowBusy(bot.id, false)
                                rowActionInFlightRef.current.delete(bot.id)
                              }
                            }}
                            className="rounded bg-[#1B1D22] p-1 text-[#B7BDC6] hover:text-white disabled:opacity-40"
                            title={bot.status === 'paused' ? '恢復' : '暫停'}
                          >
                            {bot.status === 'paused' ? (
                              <Play className="h-3.5 w-3.5 text-[#00B578]" />
                            ) : (
                              <Pause className="h-3.5 w-3.5 text-[#F96A24]" />
                            )}
                          </button>
                          <button
                            type="button"
                            onClick={() => {
                              setSelectedChartBotId(bot.id)
                              onSelectBotDetail(bot)
                            }}
                            className="inline-flex items-center gap-1 rounded bg-[#22252C] px-2.5 py-1 text-[11px] font-semibold text-white hover:bg-[#F96A24]"
                          >
                            <Activity className="h-3 w-3" /> 詳情
                          </button>
                        </div>
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            ))}

          {dockTab === 'compensation' && (
            <div className="space-y-2.5">
              <div className="flex flex-wrap items-center justify-between gap-2 rounded-lg border border-[#22252C] bg-[#0E1013] px-3 py-2 text-[11px]">
                <div className="flex flex-wrap items-center gap-2 text-[#B7BDC6]">
                  <Clock className="h-3.5 w-3.5 text-amber-400" />
                  <span>
                    意圖不滅：{isTw ? `台股 ${queuedExecution('TW', { isPaper: isPaperAccount })}` : '美股開盤緩衝後送出'}（下次執行{' '}
                    <strong className="text-amber-300">
                      {dashboard.market_session?.next_rth_exec_tw || nextExecutionFallback(isTw ? 'TW' : 'US')}
                    </strong>
                    ）｜買進價格上限{' '}
                    <strong className="text-[#F96A24]">
                      +{dashboard.settings.max_buy_gap_chase_pct ?? 2}%
                    </strong>
                    、賣出不低於目標價／含費均價；跳空時掛在上限／底價等回落或反彈，絕不撤單。手動意圖未成交每日續掛，最長 30 個交易日。
                  </span>
                </div>
                {isPaperAccount && queuedCompCount > 0 && (
                  <div className="flex shrink-0 items-center gap-1.5">
                    {queuedCompCount > 0 && (
                      <button
                        type="button"
                        disabled={isBusyAction('flush-comp')}
                        onClick={async () => {
                          setRowBusy('flush-comp', true)
                          try {
                            const res = await api.flushCompensation(true, acctId)
                            onNotify(`模擬開盤結算完成，共處理 ${res.processed} 筆補償單`)
                            await onRefresh().catch(() => onNotify('結算完成，畫面尚未更新。請重新整理並核對補償單和餘額。'))
                          } catch (e) {
                            onNotify(orderErrorNotice('補償單結算結果', e))
                          } finally {
                            setRowBusy('flush-comp', false)
                          }
                        }}
                        className="inline-flex shrink-0 items-center gap-1 rounded-md bg-purple-600 px-2.5 py-1 text-[11px] font-bold text-white hover:bg-purple-500 disabled:opacity-40"
                      >
                        <FlaskConical className="h-3.5 w-3.5" /> 模擬開盤立即結算 ({queuedCompCount})
                      </button>
                    )}
                  </div>
                )}
              </div>

              {filteredComp.length === 0 ? (
                <div className="py-8 text-center text-xs text-[#5E6673]">
                  目前無開盤補償佇列紀錄。於非正規盤時段送出手動現股、自組 ETF 或機器人單即可在此管理。
                </div>
              ) : (
                <div className="space-y-2">
                  {filteredComp.map((c) => {
                    const isBuy = c.action === 'BUY'
                    const clsMap: Record<string, string> = {
                      queued: 'bg-amber-500/20 text-amber-300',
                      processing: 'bg-sky-500/20 text-sky-300',
                      resting_limit: 'bg-[#22252C] text-[#B7BDC6]',
                      executed: 'bg-[#00B578]/20 text-[#00B578]',
                      converted_to_signal: 'bg-indigo-500/20 text-indigo-300',
                      cancelled_gap_chase: 'bg-[#22252C] text-[#848E9C]',
                      cancelled_gap_drop: 'bg-[#22252C] text-[#848E9C]',
                      expired_unfilled: 'bg-[#22252C] text-[#B7BDC6]',
                      cancelled_user: 'bg-[#22252C] text-[#848E9C]',
                      failed: 'bg-[#F23645]/20 text-[#F23645]',
                    }
                    const twSpot = isTw && c.source === 'spot'
                    const scheduled = twSpot ? twSpotSchedule(c) : c.scheduled_open_tw
                    const reason = c.resolution_note || c.reason
                    const st = {
                      lbl:
                        c.status === 'failed' && c.wait_code === 'unknown_reconcile'
                          ? 'API 自動對帳中'
                          : orderNotice(compStatusLabel(c.status, scheduled, {
                            isPaper: isPaperAccount, holiday: twSpot && c.queued_session === 'holiday',
                          }), undefined, '狀態待確認'),
                      cls:
                        c.status === 'failed' && c.wait_code === 'unknown_reconcile'
                          ? 'bg-amber-500/20 text-amber-300'
                          : clsMap[c.status] || clsMap.queued,
                    }
                    const gapLabel = gapFillLabel(c)
                    if (gapLabel && c.status === 'queued') {
                      st.lbl = c.next_retry_at ? `下次補單 ${fmtShortTime(c.next_retry_at)}` : '等待補單'
                    }
                    const waitLabel =
                      c.status === 'queued' || (c.status === 'failed' && c.wait_code === 'unknown_reconcile')
                        ? waitCodeLabel(c.wait_code, isTw ? 'TW' : 'US', c.order_type === 'MKT' ? 'best_open' : c.cap_mode, scheduled)
                        : ''
                    const daysLabel = c.status === 'queued' ? intentDaysLabel(c) : ''
                    return (
                      <div
                        key={c.id}
                        className="flex flex-col justify-between gap-2 rounded-lg border border-[#22252C] bg-[#16181D] px-3.5 py-2.5 sm:flex-row sm:items-center"
                      >
                        <div className="space-y-0.5 text-xs">
                          <div className="flex flex-wrap items-center gap-2">
                            {c.source === 'custom_etf' && (
                              <span className="rounded bg-[#F96A24]/20 px-1.5 py-0.5 text-[10px] font-bold text-[#F96A24]">
                                {c.bot_name || '自組ETF'}
                              </span>
                            )}
                            {c.source === 'bot' && c.custom_etf_id && (
                              <>
                                <EtfBadge />
                                <span className="max-w-[180px] truncate text-[11px] text-[#B7BDC6]">
                                  {c.bot_name || '機器人'}
                                </span>
                              </>
                            )}
                            {gapLabel && (
                              <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                                {gapLabel}
                              </span>
                            )}
                            <span
                              className={`rounded px-1.5 py-0.5 font-bold ${
                                isBuy ? 'bg-[#00B578]/20 text-[#00B578]' : 'bg-[#F23645]/20 text-[#F23645]'
                              }`}
                            >
                              {isBuy ? '買進' : '賣出'}
                            </span>
                            <span className="font-mono-num font-bold text-white">{c.symbol}</span>
                            <span className="font-mono-num text-[#EAECEF]">
                              {c.quantity} 股（原觸發 {fmtPrice(c.original_trigger_price, ccy)}
                              {!isBuy && c.min_sell_floor_price
                                ? ` · 底線 ${fmtPrice(c.min_sell_floor_price, ccy)}`
                                : ''}
                              ）
                            </span>
                            <span className={`rounded px-2 py-0.5 text-[10px] font-semibold ${st.cls}`}>
                              {st.lbl}
                            </span>
                            {waitLabel && (
                              <span className="rounded bg-sky-500/15 px-1.5 py-0.5 text-[10px] font-semibold text-sky-300">
                                {waitLabel}
                              </span>
                            )}
                            {daysLabel && (
                              <span className="rounded bg-[#22252C] px-1.5 py-0.5 text-[10px] font-mono-num text-[#B7BDC6]">
                                {daysLabel}
                              </span>
                            )}
                          </div>
                          <div className="text-[11px] text-[#848E9C]">
                            {orderNotice(twSpot && c.status === 'queued' ? twSpotQueueNote(reason, scheduled) : reason, undefined,
                              c.status === 'failed' ? '補償單未確認完成，請核對委託、圈存與餘額後再操作。' : '')}
                          </div>
                        </div>
                        {c.status === 'queued' && (
                          <button
                            type="button"
                            disabled={isBusyAction(c.id)}
                            onClick={async () => {
                              setRowBusy(c.id, true)
                              try {
                                await api.cancelCompensation(c.id, acctId)
                                onNotify(
                                  c.source === 'bot'
                                    ? `已取消 ${c.symbol} 排隊單，該交易日結束前機器人不會自動重排此批`
                                    : `已取消 ${c.symbol} 開盤補償排隊單`
                                )
                                await onRefresh().catch(() => onNotify('已取消排隊，畫面尚未更新。請重新整理並核對補償單與圈存。'))
                              } catch (e) {
                                onNotify(orderErrorNotice(`取消 ${c.symbol} 補償單的結果`, e))
                              } finally {
                                setRowBusy(c.id, false)
                              }
                            }}
                            className="inline-flex shrink-0 items-center gap-1 rounded-md bg-[#22252C] px-3 py-1.5 text-xs text-[#B7BDC6] hover:text-white disabled:opacity-40"
                          >
                            <X className="h-3.5 w-3.5" />{' '}
                            取消意圖
                          </button>
                        )}
                      </div>
                    )
                  })}
                </div>
              )}
            </div>
          )}

          {dockTab === 'positions' &&
            (filteredManual.length === 0 && filteredHeldEtfs.length === 0 ? (
              <div className="py-10 text-center text-xs text-[#5E6673]">
                目前無手動現股或自組 ETF 持倉，可在右側直接下單建倉
              </div>
            ) : (
              <table className="w-full min-w-[640px] text-left text-xs">
                <thead>
                  <tr className="border-b border-[#1E2128] text-[11px] text-[#848E9C]">
                    <th className="pb-2 font-normal">標的</th>
                    <th className="pb-2 text-right font-normal">持有股數</th>
                    <th className="pb-2 text-right font-normal">均價 / 現價</th>
                    <th className="pb-2 text-right font-normal">
                      {isTw ? '持倉市值 (NT$ / USD)' : '持倉市值 (USD / NT$)'}
                    </th>
                    <th className="pb-2 text-right font-normal">未實現損益</th>
                    <th className="pb-2 text-right font-normal">操作</th>
                  </tr>
                </thead>
                <tbody className="divide-y divide-[#1B1D22]">
                  {filteredHeldEtfs.map((etf) => {
                    const etfReady = etf.nav_verified !== false
                    return (
                      <tr
                        key={`etfp-${etf.id}`}
                        onClick={() => onSelectCustomEtf?.(etf.id, etf.ticker)}
                        className="cursor-pointer hover:bg-[#17191E]"
                      >
                        <td className="py-2.5">
                          <button
                            type="button"
                            onClick={() => onSelectCustomEtf?.(etf.id, etf.ticker)}
                            className="flex items-center gap-1.5 text-left font-mono-num font-bold text-white hover:text-violet-300"
                          >
                            <span>{etf.ticker}</span>
                            <span className="rounded bg-violet-500/20 px-1.5 py-0.5 text-[9px] font-bold text-violet-300">
                              自組ETF
                            </span>
                          </button>
                          <div className="text-[10px] text-[#848E9C]">{etf.name}</div>
                        </td>
                        <td className="py-2.5 text-right font-mono-num text-[#EAECEF]">
                          <div>{etf.total_shares.toLocaleString()} 股</div>
                          <div className="text-[10px] text-[#848E9C]">
                            {etf.constituents.filter((c) => c.shares > 0).length}/{etf.constituents.length} 檔成分股
                          </div>
                        </td>
                        <td className="py-2.5 text-right font-mono-num">
                          <span className="text-[#848E9C]">NAV</span>{' '}
                          <span className={etfReady ? 'text-white' : 'text-amber-300'}>
                            {etfReady ? etf.virtual_nav.toFixed(2) : '—'}
                          </span>
                          <div className={`text-[10px] ${etfReady ? colors.pnlText(etf.day_change_pct) : 'text-amber-300'}`}>
                            {etfReady ? fmtSignedPct(etf.day_change_pct) : '待驗證'}
                          </div>
                        </td>
                        <td className="py-2.5 text-right font-mono-num">
                          <div className="text-white">{fmtMoney(etf.market_value_usd, ccy)}</div>
                          <div className="text-[10px] text-[#848E9C]">
                            ≈ {fmtAltMoney(etf.market_value_usd, ccy, fxRate)}
                          </div>
                        </td>
                        <td className={`py-2.5 text-right font-mono-num font-semibold ${colors.pnlText(etf.unrealized_pnl_usd)}`}>
                          {fmtSignedMoney(etf.unrealized_pnl_usd, ccy)} ({fmtSignedPct(etf.unrealized_pnl_pct)})
                        </td>
                        <td className="py-2.5 text-right">
                          <div className="inline-flex items-center gap-1.5">
                            <button
                              type="button"
                              onClick={(e) => {
                                e.stopPropagation()
                                onSelectCustomEtf?.(etf.id, etf.ticker)
                              }}
                              className="rounded-md bg-violet-500/20 px-2.5 py-1 text-[11px] font-semibold text-violet-200 hover:bg-violet-500 hover:text-white"
                            >
                              看K線
                            </button>
                            <button
                              type="button"
                              onClick={(e) => {
                                e.stopPropagation()
                                onSelectCustomEtf?.(etf.id, etf.ticker)
                                onRightModeChange('spot')
                                etfActionSeqRef.current += 1
                                setEtfActionPrefill({
                                  etfId: etf.id,
                                  action: 'SELL',
                                  seq: etfActionSeqRef.current,
                                })
                              }}
                              className="rounded-md bg-[#F96A24]/18 px-2.5 py-1 text-[11px] font-semibold text-[#F96A24] hover:bg-[#F96A24] hover:text-white"
                            >
                              賣出
                            </button>
                          </div>
                        </td>
                      </tr>
                    )
                  })}
                  {filteredManual.map((mp) => {
                    const pSum = summarizeProtectionPlan(positionProtections[mp.symbol.toUpperCase()])
                    const isViewing = !activeCustomEtf && mp.symbol === symbol
                    return (
                    <tr
                      key={`mp-${mp.symbol}`}
                      onClick={() => {
                        onSelectCustomEtf?.(null)
                        onSymbolChange(mp.symbol)
                      }}
                      className={`cursor-pointer transition hover:bg-[#17191E] ${
                        isViewing ? 'bg-[#161922]' : ''
                      }`}
                    >
                      <td className="py-2.5">
                        <div className="flex flex-wrap items-center gap-1.5 font-mono-num font-bold text-white">
                          <span className={isViewing ? 'text-[#F96A24]' : 'hover:text-[#F96A24]'}>
                            {mp.symbol}
                          </span>
                          {pSum.badgeText && (
                            <span className="rounded bg-emerald-500/18 px-1.5 py-0.5 text-[9px] font-semibold text-emerald-300">
                              {pSum.badgeText}
                            </span>
                          )}
                        </div>
                      </td>
                      <td className="py-2.5 text-right font-mono-num text-[#EAECEF]">{mp.shares} 股</td>
                      <td className="py-2.5 text-right font-mono-num">
                        <span className="text-sky-400">{fmtPrice(mp.avg_cost, ccy)}</span>
                        <span className="mx-1 text-[#5E6673]">/</span>
                        <span className={mp.current_price != null ? 'text-white' : 'text-amber-300'}>
                          {mp.current_price != null ? fmtPrice(mp.current_price, ccy) : '—'}
                        </span>
                      </td>
                      <td className="py-2.5 text-right font-mono-num">
                        <div className="text-white">{fmtMoney(mp.market_value_usd, ccy)}</div>
                        <div className="text-[10px] text-[#848E9C]">
                          ≈ {fmtAltMoney(mp.market_value_usd, ccy, fxRate)}
                        </div>
                      </td>
                      <td className={`py-2.5 text-right font-mono-num font-semibold ${colors.pnlText(mp.unrealized_pnl_usd)}`}>
                        {fmtSignedMoney(mp.unrealized_pnl_usd, ccy)} ({fmtSignedPct(mp.unrealized_pnl_pct)})
                      </td>
                      <td className="py-2.5 text-right">
                        <div className="inline-flex flex-wrap items-center justify-end gap-1.5">
                          <button
                            type="button"
                            onClick={(e) => {
                              e.stopPropagation()
                              onSelectCustomEtf?.(null)
                              onSymbolChange(mp.symbol)
                            }}
                            className="rounded-md bg-[#22252C] px-2 py-1 text-[11px] font-semibold text-[#EAECEF] hover:bg-[#2E333E] hover:text-white"
                          >
                            看K線
                          </button>
                          {onOpenProtection && (
                            <button
                              type="button"
                              onClick={(e) => {
                                e.stopPropagation()
                                onSelectCustomEtf?.(null)
                                onSymbolChange(mp.symbol)
                                onOpenProtection(mp.symbol)
                              }}
                              className={`inline-flex items-center gap-1 rounded-md px-2 py-1 text-[11px] font-semibold ${
                                pSum.badgeText
                                  ? 'bg-emerald-500/20 text-emerald-300 hover:bg-emerald-500 hover:text-white'
                                  : 'bg-sky-500/18 text-sky-300 hover:bg-sky-500 hover:text-white'
                              }`}
                            >
                              <Shield className="h-3 w-3" />
                              止盈止損
                            </button>
                          )}
                          <button
                            type="button"
                            onClick={(e) => {
                              e.stopPropagation()
                              onSelectCustomEtf?.(null)
                              onSymbolChange(mp.symbol)
                              onRightModeChange('spot')
                              spotPrefillSeqRef.current += 1
                              setSpotPrefill({
                                seq: spotPrefillSeqRef.current,
                                symbol: mp.symbol,
                                action: 'SELL',
                                qty: mp.shares,
                                limitPrice:
                                  mp.current_price != null && mp.current_price > 0
                                    ? mp.current_price
                                    : null,
                              })
                            }}
                            className="rounded-md bg-[#F96A24]/18 px-2.5 py-1 text-[11px] font-semibold text-[#F96A24] hover:bg-[#F96A24] hover:text-white"
                          >
                            賣出試算
                          </button>
                        </div>
                      </td>
                    </tr>
                    )
                  })}
                </tbody>
              </table>
            ))}

          {dockTab === 'orders' && (
            <div className="space-y-2.5">
              {/* Broker Sync & Account Reconciliation Control Bar */}
              <div className="flex flex-wrap items-center justify-between gap-2 rounded-lg border border-[#22252C] bg-[#0E1013] px-3 py-2 text-[11px]">
                <div className="flex flex-wrap items-center gap-2 text-[#B7BDC6]">
                  <span className={`inline-flex h-2 w-2 rounded-full ${indicator}`} />
                  <span className="font-semibold text-white">
                    {hasCashSurplusOnly
                      ? `庫存與防違約正常（券商資金較本機多出 ${fmtSignedMoney(reconCashDiff, ccy)}）`
                      : reconMessage}
                  </span>
                  {isFallbackActive && (
                    <span className="rounded bg-sky-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-sky-300">
                      帳本＋餘額補償
                    </span>
                  )}
                  {(dashboard.summary.open_orders_count ?? 0) > 0 && (
                    <span className="rounded bg-amber-500/20 px-1.5 py-0.5 font-mono-num text-[10px] font-bold text-amber-300">
                      未結委託 {dashboard.summary.open_orders_count} 筆
                    </span>
                  )}
                  {dashboard.reconciliation?.last_sync_at && (
                    <span className="font-mono-num text-[10px] text-[#848E9C]">
                      上次對帳 {fmtShortTime(dashboard.reconciliation.last_sync_at)}
                    </span>
                  )}
                </div>
                <div className="flex shrink-0 items-center gap-1.5">
                  {dashboard.reconciliation?.cash?.supported &&
                    dashboard.reconciliation.cash.status === 'mismatch' && (
                      <button
                        type="button"
                        disabled={applyingCashSync}
                        onClick={() => void handleApplyCashSync(false)}
                        className="inline-flex items-center gap-1 rounded-md bg-[#F96A24] px-2.5 py-1 text-[11px] font-bold text-white hover:bg-[#FF7A38] disabled:opacity-50"
                      >
                        套用券商資金
                      </button>
                    )}
                  {shouldShowTwT0ConfirmAction(isTw, dashboard.reconciliation?.cash) && (
                    <button
                      type="button"
                      disabled={applyingCashSync}
                      onClick={() => void handleApplyCashSync(true)}
                      className="inline-flex items-center gap-1 rounded-md bg-amber-500/25 px-2.5 py-1 text-[11px] font-semibold text-amber-200 hover:bg-amber-500/40 disabled:opacity-50"
                    >
                      確認今日交割並套用
                    </button>
                  )}
                  <button
                    type="button"
                    disabled={syncingBroker}
                    onClick={handleManualBrokerSync}
                    className="inline-flex items-center gap-1 rounded-md bg-[#22252C] px-2.5 py-1 text-[11px] font-semibold text-[#EAECEF] hover:bg-[#2B2F36] disabled:opacity-50"
                  >
                    <RefreshCw className={`h-3 w-3 ${syncingBroker ? 'animate-spin' : ''}`} />
                    {isPaperAccount ? '同步模擬帳本' : '同步券商狀態'}
                  </button>
                </div>
              </div>

              {filteredOrders.length === 0 ? (
                <div className="py-10 text-center text-xs text-[#5E6673]">{feeds.ordersFailed ? '委託紀錄待更新' : '尚無委託紀錄'}</div>
              ) : (
                <table className="w-full min-w-[760px] text-left text-xs">
                  <thead>
                    <tr className="border-b border-[#1E2128] text-[11px] text-[#848E9C]">
                      <th className="pb-2 font-normal">時間</th>
                      <th className="pb-2 font-normal">標的 / 方向</th>
                      <th className="pb-2 font-normal">委託狀態</th>
                      <th className="pb-2 text-right font-normal">股數 / 價格</th>
                      <th className="pb-2 text-right font-normal">金額 / 總費用</th>
                      <th className="pb-2 pl-4 font-normal">備註明細</th>
                      <th className="pb-2 text-right font-normal">操作</th>
                    </tr>
                  </thead>
                  <tbody className="divide-y divide-[#1B1D22]">
                    {visibleOrders(filteredOrders).map((o) => {
                      const { badge: sb, note, filled, full, canResolve, retryReview, canCancel } = orderRowState(o)
                      const brokerId = o.broker_order_id?.trim()
                      return (
                        <tr key={o.id} className="hover:bg-[#17191E]">
                          <td className="py-2 font-mono-num text-[11px] text-[#848E9C]">
                            {fmtShortTime(o.created_at)}
                          </td>
                          <td className="py-2">
                            <span
                              className={`mr-1.5 rounded px-1.5 py-0.5 text-[10px] font-bold ${
                                o.action === 'BUY'
                                  ? 'bg-[#00B578]/20 text-[#00B578]'
                                  : 'bg-[#F23645]/20 text-[#F23645]'
                              }`}
                            >
                              {o.action}
                            </span>
                            <span className="font-mono-num font-bold text-white">{o.symbol}</span>
                            {isEtfBotOrder(o, dashboard.bots) && (
                              <div
                                className="mt-0.5 max-w-[160px] truncate text-[10px] text-violet-300"
                                title={o.bot_name || ''}
                              >
                                {o.bot_name || '自組ETF 機器人'}
                              </div>
                            )}
                          </td>
                          <td className="py-2">
                            <span
                              className={`rounded px-1.5 py-0.5 text-[10px] font-semibold ${sb.cls}`}
                            >
                              {sb.lbl}
                            </span>
                          </td>
                          <td className="py-2 text-right font-mono-num text-[#EAECEF]">
                            {o.quantity} 股 @ {o.fill_price != null && (canResolve || o.tentative_fill_price)
                              ? fmtMoney(o.fill_price, ccy, 4)
                              : fmtPrice(o.fill_price ?? o.limit_price, ccy)}
                          </td>
                          <td className="py-2 text-right font-mono-num">
                            <span className="text-white">{fmtMoney(o.notional_usd, ccy)}</span>
                            <span className="ml-1.5 text-[10px] text-[#848E9C]">
                              (費 {fmtMoney(o.fee_usd, ccy)})
                            </span>
                          </td>
                          <td className="max-w-xs py-2 pl-4 text-[11px] text-[#848E9C]">
                            {sb.note && <div className="min-w-44 whitespace-normal text-amber-300">{sb.note}</div>}
                            {note && <div className="whitespace-normal break-words">{note}</div>}
                          </td>
                          <td className="py-2 text-right">
                            <div className="inline-flex flex-wrap justify-end gap-1">
                              {canCancel && (
                                <button
                                  type="button"
                                  disabled={isBusyAction(o.id)}
                                  onClick={async () => {
                                    if (rowActionInFlightRef.current.has(o.id)) return
                                    rowActionInFlightRef.current.add(o.id)
                                    try {
                                      const okCancel = await dialog.confirm({
                                        title: retryReview ? '重新查詢並撤單' : '確認撤銷委託',
                                        message: retryReview
                                          ? `將向券商核對 ${o.symbol} 的掛單並嘗試撤銷剩餘 ${o.quantity - filled} 股。已成交部分仍會入帳，請核對撤單結果。`
                                          : isPaperAccount
                                          ? `確定${
                                              o.status === 'cancel_pending' ? '重新撤銷' : '撤銷'
                                            }模擬 ${o.symbol} ${o.action === 'BUY' ? '買進' : '賣出'} ${o.quantity} 股委託嗎？`
                                          : `確定向${brokerWord(acctId)}${
                                              o.status === 'cancel_pending' ? '重新發送撤銷' : '撤銷'
                                            } ${o.symbol} ${o.action === 'BUY' ? '買進' : '賣出'} ${o.quantity} 股委託嗎？`,
                                        confirmText: '確認撤單',
                                        tone: 'danger',
                                      })
                                      if (!okCancel) return
                                      setRowBusy(o.id, true)
                                      try {
                                        const res = await api.cancelOrder(o.id, acctId)
                                        const reply = cancelReplyNotice(res.message, res.order ?? o)
                                        onNotify(res.ok
                                          ? reply || '已送出撤單要求。請核對成交與剩餘圈存，確認撤單前請勿重複操作。'
                                          : orderErrorNotice('撤單', reply, o))
                                        await onRefresh().catch(() => onNotify('畫面尚未更新。請重新整理並核對撤單結果與剩餘圈存。'))
                                      } catch (e) {
                                        await onRefresh().catch(() => {})
                                        onNotify(orderErrorNotice('撤單', cancelReplyNotice(e, o), o))
                                      } finally {
                                        setRowBusy(o.id, false)
                                      }
                                    } finally {
                                      rowActionInFlightRef.current.delete(o.id)
                                    }
                                  }}
                                  className="rounded bg-[#F23645]/20 px-2 py-1 text-[10px] font-semibold text-[#F23645] hover:bg-[#F23645] hover:text-white disabled:opacity-40"
                                >
                                  {retryReview ? '重新查詢並撤單' : o.status === 'cancel_pending' ? '重試撤單' : '撤單'}
                                </button>
                              )}
                              {canResolve && (
                                <>
                                  {!full && <button
                                    type="button"
                                    disabled={isBusyAction(o.id)}
                                    onClick={async () => {
                                      if (rowActionInFlightRef.current.has(o.id)) return
                                      rowActionInFlightRef.current.add(o.id)
                                      try {
                                        const okMarkCancelled = await dialog.confirm({
                                          title: '人工結案確認',
                                          message: `請先至${orderCheckPlace(acctId)}確認 ${o.symbol} ${brokerId && !/^(MANUAL|REJ)-/i.test(brokerId) ? `（券商單號 ${brokerId}）` : ''}已無掛單且${filled ? `僅成交 ${filled} 股` : '未成交'}。若無法即時查證，將依人工核對解除剩餘圈存，這項操作不會向券商撤單。`,
                                          confirmText: '確認結案',
                                          tone: 'warning',
                                        })
                                        if (!okMarkCancelled) return
                                        setRowBusy(o.id, true)
                                        try {
                                          const res = await resolveReview(o, {
                                            action: 'mark_cancelled',
                                            note: filled ? '人工核對剩餘未成交股數並結案' : '人工核對未成交並結案',
                                          })
                                          if (!res.ok) throw new Error(res.warning || '結案結果待核對。')
                                          const notice = res.broker_verified_unfilled === true
                                            ? '已向券商確認未成交並結案'
                                            : isPaperAccount
                                              ? '模擬委託已依人工核對結案'
                                              : res.broker_verified !== false && (res.order.filled_quantity ?? 0) > 0
                                                ? '已保留成交紀錄並結束剩餘委託，請核對券商成交明細。'
                                                : orderNotice(res.warning, o, '無法向券商即時查證，已依人工核對結案並解除剩餘圈存。請立即至券商核對掛單、成交和餘額。')
                                          onNotify(notice)
                                          await onRefresh().catch(() => onNotify('結案已完成，請重新整理後核對帳本。'))
                                        } catch (e) {
                                          await handleReviewError('結案', e, o)
                                        } finally {
                                          setRowBusy(o.id, false)
                                        }
                                      } finally {
                                        rowActionInFlightRef.current.delete(o.id)
                                      }
                                    }}
                                    className="rounded bg-amber-500/20 px-2 py-1 text-[10px] font-semibold text-amber-300 hover:bg-amber-500 hover:text-slate-950 disabled:opacity-40"
                                  >
                                    {filled > 0 ? '結案剩餘未成交股數' : '未成交結案'}
                                  </button>}
                                  <button
                                    type="button"
                                    disabled={isBusyAction(o.id)}
                                    onClick={() => handleReviewFill(o, false)}
                                    className="rounded bg-[#00B578]/20 px-2 py-1 text-[10px] font-semibold text-[#00B578] hover:bg-[#00B578] hover:text-slate-950 disabled:opacity-40"
                                  >
                                    {full ? '確認成交價與手續費' : '補登已成交'}
                                  </button>
                                  {full && (
                                    <button
                                      type="button"
                                      disabled={isBusyAction(o.id)}
                                      onClick={() => handleReviewFill(o, true)}
                                      className="rounded bg-sky-500/20 px-2 py-1 text-[10px] font-semibold text-sky-300 hover:bg-sky-400 hover:text-slate-950 disabled:opacity-40"
                                    >
                                      僅補登手續費（保留待確認成交價）
                                    </button>
                                  )}
                                </>
                              )}
                              {o.manually_filled && !o.manual_fill_reversed && (
                                <button
                                  type="button"
                                  disabled={isBusyAction(o.id)}
                                  onClick={() => handleManualReversal(o)}
                                  className="rounded bg-rose-500/20 px-2 py-1 text-[10px] font-semibold text-rose-300 hover:bg-rose-500 hover:text-white disabled:opacity-40"
                                >
                                  沖銷補登
                                </button>
                              )}
                            </div>
                          </td>
                        </tr>
                      )
                    })}
                  </tbody>
                </table>
              )}
            </div>
          )}

          {dockTab === 'ledger' &&
            (filteredLedger.length === 0 ? (
              <div className="py-10 text-center text-xs text-[#5E6673]">
                {feeds.ledgerFailed ? '資金流水帳待更新' : isPaperAccount ? '尚無停利抽水紀錄（可在機器人詳情使用模擬沙盒拉升反彈體驗自動抽水）' : '尚無停利抽水紀錄'}
              </div>
            ) : (
              <table className="w-full min-w-[680px] text-left text-xs">
                <thead>
                  <tr className="border-b border-[#1E2128] text-[11px] text-[#848E9C]">
                    <th className="pb-2 font-normal">時間</th>
                    <th className="pb-2 font-normal">標的 / 停利階</th>
                    <th className="pb-2 text-right font-normal">股數 @ 賣價</th>
                    <th className="pb-2 text-right font-normal">已實現淨利</th>
                    <th className="pb-2 text-right font-normal">歸回網格本金</th>
                    <th className="pb-2 text-right font-normal">抽離現金池</th>
                  </tr>
                </thead>
                <tbody className="divide-y divide-[#1B1D22]">
                  {filteredLedger.map((e) => (
                    <tr key={e.id} className="hover:bg-[#17191E]">
                      <td className="py-2 font-mono-num text-[11px] text-[#848E9C]">
                        {fmtShortTime(e.created_at)}
                      </td>
                      <td className="py-2">
                        <span className="font-mono-num font-bold text-white">{e.symbol}</span>
                        <span className="ml-2 text-[11px] text-[#B7BDC6]">{e.tier_label}</span>
                      </td>
                      <td className="py-2 text-right font-mono-num text-[#EAECEF]">
                        {e.bot_id === 'system'
                          ? e.bot_name || '資金稽核'
                          : `${e.shares_sold} 股 @ ${fmtPrice(e.sell_price, ccy)}`}
                      </td>
                      <td className={`py-2 text-right font-mono-num font-semibold ${colors.pnlText(e.realized_profit_usd)}`}>
                        {e.bot_id === 'system' ? '—' : fmtSignedMoney(e.realized_profit_usd, ccy)}
                      </td>
                      <td className="py-2 text-right font-mono-num text-[#B7BDC6]">
                        {e.bot_id === 'system'
                          ? fmtSignedMoney(e.principal_returned_usd, ccy)
                          : fmtMoney(e.principal_returned_usd, ccy)}
                      </td>
                      <td className="py-2 text-right font-mono-num font-bold text-[#F96A24]">
                        {e.bot_id === 'system'
                          ? e.profit_skimmed_usd !== 0
                            ? fmtSignedMoney(e.profit_skimmed_usd, ccy)
                            : '—'
                          : `+${fmtMoney(e.profit_skimmed_usd, ccy)}`}
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            ))}
        </div>
      </div>
        }
      />

      {extractModalBot && (
        <ExtractGridProfitModal
          bot={extractModalBot}
          accountId={acctId}
          currency={ccy}
          onClose={() => setExtractModalBot(null)}
          onExtracted={async (msg) => {
            await onRefresh()
            onNotify(msg)
          }}
        />
      )}

      <CashDeficitAckModal
        open={deficitAckOpen}
        hideBalance={hideBalance}
        onClose={() => setDeficitAckOpen(false)}
        accountId={acctId}
        accountLabel={dashboard.account?.label || (isTw ? '永豐台股實盤' : '永豐美股實盤')}
        currency={ccy}
        skimmedPool={dashboard.pools.skimmed_cash_pool_usd}
        brokerCash={brokerCashForReview(recon)}
        localExpected={recon?.cash?.local_expected_broker_usd ?? null}
        diffAmount={showCashDeficitDetails ? reconCashDiff : null}
        twT0Unconfirmed={Boolean(isTw && recon?.cash?.tw_t0_debit_unconfirmed)}
        twT0PendingAmount={recon?.cash?.tw_t0_pending_amount_twd ?? null}
        twT0PendingSide={recon?.cash?.tw_t0_pending_side ?? ''}
        onRefresh={onRefresh}
        onAcknowledged={async (res) => {
          await onRefresh(res.reconciliation)
          onNotify(hideBalance ? '已登記資金短少原因並完成帳本核對' : res.message)
        }}
      />
    </div>
  )
}
