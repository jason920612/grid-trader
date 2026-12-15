import { useEffect, useRef, useState, type ReactNode } from 'react'
import {
  AlertTriangle,
  ArrowDownLeft,
  ArrowLeft,
  ArrowUpRight,
  Bot,
  Calculator,
  Clock,
  Grid3X3,
  Landmark,
  Layers,
  Receipt,
  Rocket,
  ShieldAlert,
  TrendingDown,
} from 'lucide-react'
import { useAppDialog } from './AppDialogProvider'
import { resolveEffectiveFreeCash } from '../utils/cashDisplay'
import { ClassicGridPanel } from './ClassicGridPanel'
import { EtfBasketLegs } from './EtfBasketLegs'
import type { ClassicGridChartOverlay } from './GridChart'
import {
  api,
  clearPendingOrderKey,
  getOrCreatePendingOrderKey,
  getSelectedAccountId,
  getUnresolvedUnknownOrders,
  isAmbiguousOrderError,
  isDefiniteRejectionError,
  markPendingOrderUnknown,
} from '../api'
import type {
  AnchorMode,
  BrokerType,
  ColorScheme,
  ManualPositionItem,
  MarketSessionInfo,
  PoolAllocation,
  PreviewResult,
  QueuedCompensationOrder,
  SpotPreviewResult,
  StrategyType,
  TifType,
} from '../types'
import {
  accountCurrency,
  fmtAltMoney,
  fmtBotPrice,
  fmtMoney,
  fmtPrice,
  fmtSignedMoney,
  getMarketColors,
  isLiveAccount,
  isPaperAccount,
  isSimAccount,
  isTwAccount,
} from '../utils/format'
import { sumLegCost } from '../utils/botInstrument'
import { queueHintText } from '../utils/compStatus'
import { accountShortLabel, botExecutionRule, brokerWord, cashPoolLabel, orderCheckPlace, queuedExecution } from '../utils/marketCopy'
import { useCustomEtfRequestable } from '../utils/liveCustomEtfs'

export type RightPanelMode = 'bot' | 'spot'

interface RightTradePanelProps {
  symbol: string
  /** Custom ETF mode: `symbol` is the ETF ticker and `currentPrice` its synthetic NAV */
  customEtfId?: string | null
  /** Custom ETF mode: replaces the spot ticket, which can only trade real stock symbols */
  etfManualPanel?: ReactNode
  currentPrice: number
  priceReady?: boolean
  fxRate: number
  mode: RightPanelMode
  onModeChange: (m: RightPanelMode) => void
  initialSpotSeq?: number
  initialSpotSymbol?: string
  initialSpotAction?: 'BUY' | 'SELL'
  initialSpotQty?: number
  initialLimitPrice?: number | null
  pools: PoolAllocation
  totalHoldingsUsd: number
  totalUnrealizedPnlUsd: number
  manualPositions: ManualPositionItem[]
  killSwitch: boolean
  colorScheme: ColorScheme
  brokerType?: BrokerType
  marketSession?: MarketSessionInfo
  maxBuyGapChasePct?: number
  maxSellGapDropPct?: number
  stagedBuyReservedUsd?: number
  activeCompSig?: string
  activeBotsReserveSig?: string
  riskSettingsSig?: string
  protectActiveBotReserve?: boolean
  openOrdersCount?: number
  effectiveFreeCashUsd?: number
  cashBlockActive?: boolean
  enforceRthInPaper?: boolean
  showMainAccountFooter?: boolean
  onPreviewUpdate?: (preview: PreviewResult | null, strategy: StrategyType) => void
  onClassicGridOverlayChange?: (overlay: ClassicGridChartOverlay | null) => void
  onPrefillApplied?: () => void
  onCompleted: () => Promise<void>
  onOpenWallet: () => void
  onOpenCustomETF?: () => void
  onOpenCashDeficitAck?: () => void
  onNotify: (msg: string) => void
}

export function RightTradePanel({
  symbol,
  customEtfId = null,
  etfManualPanel,
  currentPrice,
  priceReady = true,
  fxRate,
  mode,
  onModeChange,
  initialSpotSeq,
  initialSpotSymbol,
  initialSpotAction,
  initialSpotQty,
  initialLimitPrice,
  pools,
  totalHoldingsUsd,
  totalUnrealizedPnlUsd,
  manualPositions,
  killSwitch,
  colorScheme,
  brokerType = 'paper',
  marketSession,
  maxBuyGapChasePct = 2.0,
  stagedBuyReservedUsd = 0,
  activeCompSig = '',
  activeBotsReserveSig = '',
  riskSettingsSig = '',
  protectActiveBotReserve = true,
  openOrdersCount = 0,
  effectiveFreeCashUsd,
  cashBlockActive = false,
  enforceRthInPaper = false,
  showMainAccountFooter = true,
  onPreviewUpdate,
  onClassicGridOverlayChange,
  onPrefillApplied,
  onCompleted,
  onOpenWallet,
  onOpenCustomETF,
  onOpenCashDeficitAck,
  onNotify,
}: RightTradePanelProps) {
  const dialog = useAppDialog()
  const colors = getMarketColors(colorScheme)
  const isTw = isTwAccount(brokerType)
  const ccy = accountCurrency(brokerType)
  const isPaper = isPaperAccount(brokerType)
  const isUsShioaji = brokerType === 'shioaji_sim' || brokerType === 'shioaji_live'
  const isEtf = Boolean(customEtfId)
  const etfRequestable = useCustomEtfRequestable(brokerType, customEtfId || '')
  const navText = (p: number) => fmtBotPrice({ custom_etf_id: customEtfId }, p, ccy)

  // ---------- Bot Creation Sub-state ----------
  const [botStep, setBotStep] = useState<'catalog' | 'form' | 'classic_grid'>('catalog')
  const [strategyType, setStrategyType] = useState<StrategyType>('wide_grid')
  const [anchorMode, setAnchorMode] = useState<AnchorMode>('deep_dip')
  const [budgetUsd, setBudgetUsd] = useState(isTw ? 150000 : 19272)
  const [w1, setW1] = useState(25)
  const [w2, setW2] = useState(31)
  const [w3, setW3] = useState(44)
  const [d1, setD1] = useState(0)
  const [d2, setD2] = useState(10)
  const [d3, setD3] = useState(20)
  const [tp1, setTp1] = useState(18)
  const [tp2, setTp2] = useState(30)
  const [trailingStop, setTrailingStop] = useState(9)
  const [skimRatio, setSkimRatio] = useState(70)
  const [immediateT1, setImmediateT1] = useState(true)
  const [manualRefHigh, setManualRefHigh] = useState('')
  const [botPreview, setBotPreview] = useState<PreviewResult | null>(null)
  const [botPreviewSig, setBotPreviewSig] = useState('')
  const [botPreviewErr, setBotPreviewErr] = useState('')
  const [botPreviewRetry, setBotPreviewRetry] = useState(0)
  const [botSubmitting, setBotSubmitting] = useState(false)
  const botInFlightRef = useRef(false)
  const spotInFlightRef = useRef(false)

  // ---------- Manual Spot Trading Sub-state ----------
  const [spotAction, setSpotAction] = useState<'BUY' | 'SELL'>(initialSpotAction || 'BUY')
  const [orderType, setOrderType] = useState<'LMT' | 'MKT'>('LMT')
  const [tif, setTif] = useState<TifType>(isTw ? 'ROD' : 'DAY')
  const [limitPrice, setLimitPrice] = useState<string>(
    priceReady && currentPrice > 0 ? currentPrice.toFixed(2) : ''
  )
  const [quantity, setQuantity] = useState<number>(initialSpotQty ?? (isTw ? 100 : 10))
  const [targetUsd, setTargetUsd] = useState<string>('')
  const [spotNote, setSpotNote] = useState('')
  const [queueForOpen, setQueueForOpen] = useState(false)
  const [spotPreview, setSpotPreview] = useState<SpotPreviewResult | null>(null)
  const [spotPreviewErr, setSpotPreviewErr] = useState<string>('')
  const [spotPreviewSig, setSpotPreviewSig] = useState<string>('')
  const spotPreviewSigRef = useRef<string>('')
  const [spotSubmitting, setSpotSubmitting] = useState(false)

  const isOffHours = marketSession ? !marketSession.can_execute_rth_now : false
  const isTwPreopenMkt = isTw && Boolean(marketSession?.is_preopen_auction) && orderType === 'MKT'
  const forceQueueOffHours = (isOffHours && (!isPaper || enforceRthInPaper)) || isTwPreopenMkt
  const willQueueForOpen = forceQueueOffHours || (isOffHours && queueForOpen)

  const isTwCommonMultiple = quantity >= 1000 && quantity % 1000 === 0
  const heldPos = manualPositions.find((p) => p.symbol === symbol) || null
  const lastPriceInitSymbolRef = useRef<string>('')
  const prevSymbolRef = useRef<string>(symbol)
  const appliedPrefillSeqRef = useRef<number>(0)

  // P1-12: Immediately clear stale limitPrice & spotPreview whenever symbol changes!
  useEffect(() => {
    if (prevSymbolRef.current !== symbol) {
      prevSymbolRef.current = symbol
      lastPriceInitSymbolRef.current = ''
      setLimitPrice('')
      setManualRefHigh('')
      setSpotPreview(null)
      setSpotPreviewErr('')
      setTargetUsd('')
    }
  }, [symbol])

  // P1-12 & P1-22: Apply explicit click prefills ONCE per unique seq; never overwrite user edits on WS refresh!
  useEffect(() => {
    if (
      initialSpotSeq &&
      initialSpotSeq !== appliedPrefillSeqRef.current &&
      initialSpotSymbol === symbol
    ) {
      appliedPrefillSeqRef.current = initialSpotSeq
      if (initialSpotAction) setSpotAction(initialSpotAction)
      if (initialSpotQty !== undefined) setQuantity(initialSpotQty)
      if (initialLimitPrice && initialLimitPrice > 0) {
        lastPriceInitSymbolRef.current = symbol
        setOrderType('LMT')
        setLimitPrice(initialLimitPrice.toFixed(2))
      } else if (initialLimitPrice === null) {
        // R4 P3-2: Explicitly leave limit price EMPTY when the holding has no real live quote!
        lastPriceInitSymbolRef.current = symbol
        setOrderType('LMT')
        setLimitPrice('')
      }
      onPrefillApplied?.()
      return
    }
    if (priceReady && currentPrice > 0 && lastPriceInitSymbolRef.current !== symbol) {
      lastPriceInitSymbolRef.current = symbol
      setLimitPrice(currentPrice.toFixed(2))
    }
  }, [
    symbol,
    priceReady,
    currentPrice,
    initialSpotSeq,
    initialSpotSymbol,
    initialSpotAction,
    initialSpotQty,
    initialLimitPrice,
    onPrefillApplied,
  ])

  // P1-8: Enforce US vs TW market order rules in UI
  useEffect(() => {
    if (isTw) {
      if (!['ROD', 'IOC', 'FOK'].includes(tif)) {
        setTif('ROD')
      }
      // Wave 2 (A9): odd-lot / mixed MKT is allowed — the backend converts it into a protective LMT ROD.
      // IOC/FOK still require whole lots (exchange rule).
      if (!isTwCommonMultiple && (tif === 'IOC' || tif === 'FOK')) setTif('ROD')
    } else {
      if (!['DAY', 'ATC'].includes(tif)) {
        setTif('DAY')
      }
      if (isUsShioaji && spotAction === 'BUY' && orderType === 'MKT' && !willQueueForOpen) {
        setOrderType('LMT')
      }
      if (isUsShioaji && orderType === 'MKT' && tif === 'ATC') {
        setTif('DAY')
      }
    }
  }, [isTw, isTwCommonMultiple, isUsShioaji, spotAction, orderType, tif, willQueueForOpen])

  const parsedManualRefHigh = anchorMode === 'swing_high' && !isEtf ? Number(manualRefHigh) : NaN
  const botParams = {
    symbol,
    ...(customEtfId ? { custom_etf_id: customEtfId } : {}),
    strategy_type: strategyType,
    anchor_mode: anchorMode,
    ...(Number.isFinite(parsedManualRefHigh) && parsedManualRefHigh > 0
      ? { reference_high: parsedManualRefHigh }
      : {}),
    budget_usd: budgetUsd,
    tranche_weights: [w1, w2, w3],
    buy_drops_pct: [d1, d2, d3],
    tp1_pct: tp1,
    tp2_pct: tp2,
    trailing_stop_pct: trailingStop,
  }
  const botParamsSig = JSON.stringify(botParams)
  // A basket may only be created from a preview of exactly these inputs: every batch must afford every constituent
  const etfPreviewFresh = Boolean(botPreview && botPreviewSig === botParamsSig && !botPreviewErr)
  const etfBudgetShort = isEtf && botPreview?.budget_sufficient === false
  // The basket plan moves with the NAV, so re-price it whenever the dashboard brings a new one
  const etfPreviewNav = isEtf ? currentPrice : 0

  // Clear Classic Grid preview overlay whenever leaving classic_grid step or switching to ETF / spot
  useEffect(() => {
    if (mode !== 'bot' || botStep !== 'classic_grid' || isEtf) {
      onClassicGridOverlayChange?.(null)
    }
  }, [mode, botStep, isEtf, onClassicGridOverlayChange])

  // Live Bot Preview
  useEffect(() => {
    if (mode !== 'bot' || botStep !== 'form' || (isEtf && !etfRequestable)) {
      onPreviewUpdate?.(null, strategyType)
      return
    }
    let alive = true
    let retryTimer: ReturnType<typeof setTimeout> | undefined
    const timer = setTimeout(() => {
      api
        .previewBot(
          { ...botParams, budget_usd: Math.max(budgetUsd, 100) },
          brokerType
        )
        .then((res) => {
          if (alive) {
            setBotPreview(res)
            setBotPreviewSig(botParamsSig)
            setBotPreviewErr('')
            onPreviewUpdate?.(res, strategyType)
          }
        })
        .catch((e) => {
          if (!alive) return
          setBotPreviewErr((e as Error).message || '試算失敗')
          retryTimer = setTimeout(() => setBotPreviewRetry((n) => n + 1), 15_000)
        })
    }, 150)
    return () => {
      alive = false
      clearTimeout(timer)
      clearTimeout(retryTimer)
    }
  }, [
    mode,
    botStep,
    symbol,
    strategyType,
    anchorMode,
    manualRefHigh,
    budgetUsd,
    w1,
    w2,
    w3,
    d1,
    d2,
    d3,
    tp1,
    tp2,
    trailingStop,
    brokerType,
    onPreviewUpdate,
    isEtf,
    customEtfId,
    etfRequestable,
    etfPreviewNav,
    botPreviewRetry,
  ])

  // P3-5 / R2 P3-1: Auto-poll preview every 15s while BUY is blocked OR preview errored (null) with valid inputs!
  const [previewRefreshTick, setPreviewRefreshTick] = useState(0)
  const parsedLimitForPoll = Number(limitPrice)
  const validInputsForPoll = Boolean(
    priceReady &&
      quantity > 0 &&
      (orderType === 'MKT' || (Number.isFinite(parsedLimitForPoll) && parsedLimitForPoll > 0))
  )
  const shouldPollSpotPreview = Boolean(
    mode === 'spot' &&
      !isEtf &&
      validInputsForPoll &&
      (!spotPreview || (spotAction === 'BUY' && !spotPreview.sufficient_funds))
  )
  useEffect(() => {
    if (!shouldPollSpotPreview) return
    const id = window.setInterval(() => {
      setPreviewRefreshTick((t) => t + 1)
    }, 15_000)
    return () => window.clearInterval(id)
  }, [shouldPollSpotPreview])

  // P2-12: Exact signature of current spot ticket inputs so an outdated preview can NEVER authorize a changed order!
  const parsedLimitVal = Number(limitPrice)
  const currentSpotPreviewSig = JSON.stringify([
    brokerType,
    symbol,
    spotAction,
    orderType,
    tif,
    Math.max(0, Math.floor(quantity || 0)),
    orderType === 'LMT' ? (Number.isFinite(parsedLimitVal) ? parsedLimitVal : null) : null,
    willQueueForOpen,
  ])

  // Live Spot Pre-trade Fee & Net Settlement Preview (P1-12 / P2-12: verify symbol & exact input signature!)
  useEffect(() => {
    if (mode !== 'spot' || isEtf) return
    const parsedPrice = Number(limitPrice)
    const reqSig = currentSpotPreviewSig
    if (!priceReady || (orderType === 'LMT' && !(parsedPrice > 0))) {
      setSpotPreview(null)
      setSpotPreviewErr('')
      setSpotPreviewSig('')
      spotPreviewSigRef.current = ''
      return
    }
    // Immediately invalidate stale preview when inputs diverge so Confirm button disables until fresh preview arrives
    if (spotPreviewSigRef.current !== reqSig) {
      setSpotPreview(null)
      setSpotPreviewErr('')
      setSpotPreviewSig('')
      spotPreviewSigRef.current = ''
    }
    let alive = true
    const ctrl = new AbortController()
    const timer = setTimeout(() => {
      api
        .previewSpotOrder(
          {
            symbol,
            action: spotAction,
            order_type: orderType,
            tif,
            quantity: Math.max(0, Math.floor(quantity || 0)),
            limit_price: orderType === 'LMT' ? parsedPrice : null,
            queue_for_open: willQueueForOpen,
          },
          brokerType,
          ctrl.signal
        )
        .then((res) => {
          if (alive && !ctrl.signal.aborted && res.symbol === symbol) {
            setSpotPreview(res)
            setSpotPreviewErr('')
            setSpotPreviewSig(reqSig)
            spotPreviewSigRef.current = reqSig
          }
        })
        .catch((e) => {
          if (alive && !ctrl.signal.aborted) {
            setSpotPreview(null)
            setSpotPreviewErr((e as Error)?.message || '委託試算暫時無法連線，系統將自動重試')
            setSpotPreviewSig('')
            spotPreviewSigRef.current = ''
          }
        })
    }, 100)
    return () => {
      alive = false
      clearTimeout(timer)
      ctrl.abort()
    }
  }, [
    mode,
    isEtf,
    symbol,
    priceReady,
    spotAction,
    orderType,
    tif,
    quantity,
    limitPrice,
    willQueueForOpen,
    currentSpotPreviewSig,
    pools.broker_cash_usd,
    pools.skimmed_cash_pool_usd,
    stagedBuyReservedUsd,
    heldPos?.shares,
    activeCompSig,
    activeBotsReserveSig,
    riskSettingsSig,
    protectActiveBotReserve,
    openOrdersCount,
    effectiveFreeCashUsd,
    cashBlockActive,
    brokerType,
    previewRefreshTick,
  ])

  const openBotTemplate = (preset: 'wide_grid' | 'core_dca' | 'deep_martingale') => {
    if (preset === 'core_dca') {
      setStrategyType('core_dca')
      setAnchorMode('deep_dip')
      setBudgetUsd(isTw ? 100000 : 7709)
      setW1(34)
      setW2(33)
      setW3(33)
      setD1(0)
      setD2(8)
      setD3(16)
      setImmediateT1(true)
    } else if (preset === 'deep_martingale') {
      setStrategyType('wide_grid')
      setAnchorMode('deep_dip')
      setBudgetUsd(isTw ? 200000 : 19272)
      setW1(20)
      setW2(30)
      setW3(50)
      setD1(0)
      setD2(10)
      setD3(20)
      setTp1(15)
      setTp2(28)
      setTrailingStop(8)
      setImmediateT1(true)
    } else {
      setStrategyType('wide_grid')
      setAnchorMode('deep_dip')
      setBudgetUsd(isTw ? 150000 : 19272)
      setW1(25)
      setW2(31)
      setW3(44)
      setD1(0)
      setD2(10)
      setD3(20)
      setTp1(18)
      setTp2(30)
      setTrailingStop(9)
      setImmediateT1(true)
    }
    setBotStep('form')
  }

  const botMountedRef = useRef(true)
  const botSubmitAbortRef = useRef<AbortController | null>(null)
  useEffect(() => {
    botMountedRef.current = true
    return () => {
      botMountedRef.current = false
      botSubmitAbortRef.current?.abort()
    }
  }, [])

  const handleCreateBot = async () => {
    if (botSubmitting || botInFlightRef.current || killSwitch) return
    botInFlightRef.current = true
    setBotSubmitting(true)
    try {
      await _handleCreateBotInner()
    } finally {
      botInFlightRef.current = false
      if (botMountedRef.current) setBotSubmitting(false)
    }
  }

  const _handleCreateBotInner = async () => {
    const isStillValidContext = () => {
      if (!botMountedRef.current) return false
      const sel = getSelectedAccountId()
      return !sel || sel === brokerType
    }
    if (killSwitch) {
      onNotify('緊急停止開啟中，禁止建立機器人')
      return
    }
    // P1-4: Warn before creating a duplicate bot when an unresolved unknown order exists for this symbol!
    const unresolvedSameSym = getUnresolvedUnknownOrders().filter(
      (u) => u.accountId === brokerType && u.summary.includes(symbol)
    )
    if (unresolvedSameSym.length > 0) {
      const proceed = await dialog.confirm({
        title: '⚠️ 防重複建立警示',
        message: `標的 ${symbol} 目前尚有 ${unresolvedSameSym.length} 筆「結果不明」之委託／建單未核對：\n${unresolvedSameSym
          .map((u) => `• ${u.summary}`)
          .join('\n')}\n\n請先至${orderCheckPlace(brokerType)}確認是否已成立。若確定仍要送出（相同條件將沿用原防重複鍵），請按確認。`,
        confirmText: '確認仍要送出',
        tone: 'danger',
      })
      if (!proceed || !isStillValidContext()) return
    }
    // P0-1: Always require explicit confirmation before creating a bot on any non-paper broker (especially Live!)
    if (!isPaper) {
      const modeLbl = isLiveAccount(brokerType)
        ? isTw
          ? '【🔴 永豐台股實盤 LIVE】'
          : '【🔴 永豐美股實盤 LIVE】'
        : `【${accountShortLabel(brokerType)}】`
      // Re-price right before confirming: bots trade without further prompts, so the user must see exactly
      // which tranches are already triggered (e.g. a 52W-high bot on a -30% stock buys all 3 at once).
      let fresh: PreviewResult
      botSubmitAbortRef.current?.abort()
      const ctrl = new AbortController()
      botSubmitAbortRef.current = ctrl
      try {
        fresh = await api.previewBot(botParams, brokerType, ctrl.signal)
      } catch (e) {
        if (!isStillValidContext() || ctrl.signal.aborted) return
        onNotify(`無法試算 ${symbol}，尚未建立機器人：${(e as Error).message}`)
        return
      }
      if (!isStillValidContext()) return
      if (fresh.untradable_reason || fresh.budget_sufficient === false) {
        setBotPreview(fresh)
        onNotify(`無法建立：${fresh.untradable_reason || '預算不足以讓每一批買進所有成分股'}`)
        return
      }
      const requestedT1 = anchorMode === 'deep_dip' && immediateT1
      const buyNow = fresh.immediate_tranches.length > 0 ? fresh.immediate_tranches : requestedT1 ? [1] : []
      const buyNowCost =
        fresh.immediate_tranches.length > 0
          ? fresh.immediate_cost_usd
          : isEtf
          ? sumLegCost(fresh.tranches[0]?.etf_legs)
          : (fresh.tranches[0]?.planned_shares ?? 0) * fresh.current_price
      const whenTxt =
        marketSession && !marketSession.can_execute_rth_now
          ? requestedT1
            ? `排入 ${marketSession.next_rth_exec_tw || '次交易日開盤'} 自動送單（價格上限保護，未成交每日續掛直到成交）`
            : isTw && !isEtf
            ? '於次一交易日 08:30 起在有效買點掛出 ROD 限價單'
            : '於開盤後若仍在買點內自動送單'
          : '立即自動送單'
      const buyNowTxt =
        buyNow.length > 0
          ? `\n\n⚠️ 現價 ${navText(fresh.current_price)} 已符合第 ${buyNow.join('、')} 批買進條件，建立後將${whenTxt}，預估約 ${fmtMoney(buyNowCost, ccy)}${
              buyNow.length > 1 ? `（共 ${buyNow.length} 批，幾乎同時買進，失去分批攤平效果）` : ''
            }！`
          : isTw && !isEtf
          ? `\n\n現價 ${navText(fresh.current_price)} 尚未觸及買點：建立後即於今日漲跌停範圍內的有效買點掛出 ROD 限價單（盤外則 08:30 起），價格到了才成交。`
          : `\n\n現價 ${navText(fresh.current_price)} 尚未觸及買點，建立後先盯盤，不會立即買進。`
      const ok = await dialog.confirm({
        title: `${modeLbl} 確認建立機器人`,
        message: `標的：${symbol}${
          isEtf ? `（自組 ETF，每批買進 ${fresh.tranches[0]?.etf_legs?.length ?? 0} 檔成分股）` : ''
        }\n預算：${fmtMoney(budgetUsd, ccy)}\n執行：${isTw && !isEtf ? botExecutionRule('TW') : '觸價直接自動掛單'}，可隨時停止加碼、暫停或急停${buyNowTxt}\n\n確定建立？`,
        confirmText: '確認建立',
        tone: isLiveAccount(brokerType) ? 'danger' : 'warning',
      })
      if (!ok || !isStillValidContext()) return
    }
    if (!isStillValidContext()) return
    const sig = JSON.stringify([
      brokerType,
      symbol,
      strategyType,
      'full_auto',
      anchorMode,
      ...(Number.isFinite(parsedManualRefHigh) && parsedManualRefHigh > 0 ? [parsedManualRefHigh] : []),
      budgetUsd,
      w1,
      w2,
      w3,
      d1,
      d2,
      d3,
      tp1,
      tp2,
      trailingStop,
      skimRatio,
      immediateT1,
      ...(customEtfId ? [customEtfId] : []),
    ])
    const botSummary = `建立 ${symbol} 機器人（${fmtMoney(budgetUsd, ccy)}）`
    const idemKey = getOrCreatePendingOrderKey('bot', brokerType, sig, 'bot', botSummary)
    try {
      const created = await api.createBot(
        {
          ...botParams,
          execution_mode: 'full_auto',
          skim_ratio_pct: skimRatio,
          immediate_first_tranche: anchorMode === 'deep_dip' && immediateT1,
        },
        brokerType,
        idemKey
      )
      const hasUnknownTranche = created.tranches.some(
        (t) =>
          t.status === 'unknown' ||
          (t.etf_legs || []).some((l) => /不明|unknown/i.test(l.last_error || ''))
      )
      if (hasUnknownTranche) {
        // P1-4: Retain idempotency key & trigger persistent global unknown-order warning banner!
        markPendingOrderUnknown(
          'bot',
          brokerType,
          sig,
          botSummary,
          '第 1 批開單買進委託結果不明（券商回應逾時），請先核對再決定是否重試',
          idemKey
        )
      } else {
        clearPendingOrderKey('bot', brokerType, sig)
      }
      const t1 = created.tranches[0]
      const t1Txt =
        hasUnknownTranche
          ? '；⚠️ 第 1 批委託結果不明，請先核對上方警示與券商 App，切勿重複建立'
          : anchorMode !== 'deep_dip' || !immediateT1
          ? ''
          : t1?.status === 'filled'
          ? '，第 1 批已成交'
          : t1?.status === 'submitted'
          ? '，第 1 批已送出等待成交'
          : isEtf && (t1?.filled_shares ?? 0) > 0
          ? '，第 1 批部分成交，缺口將自動補單'
          : forceQueueOffHours
          ? '，第 1 批請至「開盤補償」確認排隊狀態'
          : '；⚠️ 第 1 批尚未送出（急停、現金不足、報價或券商異常），條件恢復且價格在買點內才會自動送單'
      onNotify(`已建立 ${symbol} 自動網格機器人${t1Txt}`)
      if (botMountedRef.current) setBotStep('catalog')
      await onCompleted()
    } catch (e) {
      if (isDefiniteRejectionError(e)) {
        clearPendingOrderKey('bot', brokerType, sig)
        onNotify(`建立失敗：${(e as Error).message}`)
      } else {
        markPendingOrderUnknown('bot', brokerType, sig, botSummary, (e as Error).message, idemKey)
        onNotify(
          isAmbiguousOrderError(e)
            ? `⚠️ ${(e as Error).message}`
            : `⚠️ 建單結果不明（${(e as Error).message}），請先檢查機器人列表與歷史委託，切勿重複建立`
        )
      }
    }
  }

  const effectiveUnitPrice =
    orderType === 'MKT'
      ? spotPreview?.quote.price || (priceReady && currentPrice > 0 ? currentPrice : 0)
      : Number(limitPrice) || (priceReady && currentPrice > 0 ? currentPrice : 0)

  const handleUsdToShares = (val: string) => {
    setTargetUsd(val)
    const usd = Number(val)
    const feeRatePct = spotPreview?.fees.applied_fee_rate_pct ?? 0.08
    if (usd > 0 && effectiveUnitPrice > 0) {
      setQuantity(Math.max(0, Math.floor(usd / (effectiveUnitPrice * (1 + feeRatePct / 100)))))
    }
  }

  const applyPct = (pct: number) => {
    setTargetUsd('')
    if (spotAction === 'BUY') {
      setQuantity(Math.floor(((spotPreview?.max_buyable_shares ?? 0) * pct) / 100))
    } else {
      const held = spotPreview?.held_shares ?? heldPos?.shares ?? 0
      setQuantity(pct === 100 ? held : Math.floor((held * pct) / 100))
    }
  }

  const handlePlaceSpot = async () => {
    if (spotSubmitting || spotInFlightRef.current) return
    spotInFlightRef.current = true
    try {
      await _handlePlaceSpotInner()
    } finally {
      spotInFlightRef.current = false
    }
  }

  const _handlePlaceSpotInner = async () => {
    if (isEtf) return
    const parsedLimit = Number(limitPrice)
    if (
      !spotPreview ||
      spotPreview.symbol !== symbol ||
      spotPreviewSig !== currentSpotPreviewSig ||
      quantity <= 0
    ) {
      return
    }
    if (orderType === 'LMT' && !(parsedLimit > 0)) {
      onNotify('請輸入大於 0 的有效限價')
      return
    }
    const verb = spotAction === 'BUY' ? '買進' : '賣出'
    // P2-6: Warn explicitly before sending ANY new order on a symbol that already has an unresolved unknown order!
    const unresolvedSameSym = getUnresolvedUnknownOrders().filter(
      (u) => u.accountId === brokerType && u.summary.includes(symbol)
    )
    if (unresolvedSameSym.length > 0) {
      const proceed = await dialog.confirm({
        title: '⚠️ 防重複下單警示',
        message: `標的 ${symbol} 目前尚有 ${unresolvedSameSym.length} 筆「結果不明」之委託未核對：\n${unresolvedSameSym.map((u) => `• ${u.summary}`).join('\n')}\n\n請先至${orderCheckPlace(brokerType).replace('歷史委託', '「歷史委託」')}確認是否已成立。\n若確定要送出此筆委託（相同條件將沿用原防重複鍵），請按確認。`,
        confirmText: '確認仍要送出',
        tone: 'danger',
      })
      if (!proceed) return
    }
    // P3-2: Show the backend tick-aligned unit_price in the confirmation prompt (not raw unaligned input!)
    const effectiveConfirmPrice =
      orderType === 'LMT'
        ? Number(spotPreview.fees.unit_price || parsedLimit)
        : priceReady && currentPrice > 0
        ? currentPrice
        : 0
    // P2-16: Always require explicit confirmation before firing real/sim broker orders!
    if (!isPaper) {
      const modeLbl = isLiveAccount(brokerType)
        ? isTw
          ? '【🔴 永豐台股實盤 LIVE】'
          : '【🔴 永豐美股實盤 LIVE】'
        : `【${accountShortLabel(brokerType)}】`
      const tickAdjustedNote =
        orderType === 'LMT' && Math.abs(effectiveConfirmPrice - parsedLimit) > 1e-6
          ? `（已對齊跳動檔位，原輸入 ${fmtPrice(parsedLimit, ccy)}）`
          : ''
      const priceTxt =
        orderType === 'LMT'
          ? `限價 ${fmtPrice(effectiveConfirmPrice, ccy)}${tickAdjustedNote}`
          : willQueueForOpen
          ? effectiveConfirmPrice > 0
            ? `預約開盤市價（參考 ${fmtPrice(effectiveConfirmPrice, ccy)}，開盤後自動以當時最佳價成交）`
            : '預約開盤市價（開盤後自動以當時最佳價成交）'
          : effectiveConfirmPrice > 0
          ? `市價 (約 ${fmtPrice(effectiveConfirmPrice, ccy)})`
          : '市價'
      const lotLine =
        isTw && spotPreview.fees.tw_lot_summary_zh
          ? `\n整股＋零股委託：${spotPreview.fees.tw_lot_summary_zh}`
          : ''
      // P1-05: Display current reference price & signed deviation % on live/sim limit orders, warning on large deviation.
      let refDevLine = ''
      let largeDeviation = false
      if (orderType === 'LMT' && priceReady && currentPrice > 0 && effectiveConfirmPrice > 0) {
        const devPct = ((effectiveConfirmPrice - currentPrice) / currentPrice) * 100
        const signedDev = `${devPct >= 0 ? '+' : ''}${devPct.toFixed(2)}%`
        refDevLine = `\n參考現價：${fmtPrice(currentPrice, ccy)}（限價偏離 ${signedDev}）`
        const adverseLarge = (spotAction === 'BUY' && devPct >= 2) || (spotAction === 'SELL' && devPct <= -2)
        if (Math.abs(devPct) >= 3 || adverseLarge) {
          largeDeviation = true
          refDevLine += `\n⚠️【大幅偏離警告】限價偏離最新參考價達 ${signedDev}，請確認價格未過期或誤植！`
        }
      }
      const ok = await dialog.confirm({
        title: `${modeLbl} 確認下單`,
        message: `標的：${symbol}\n方向：${verb} ${quantity.toLocaleString()} 股\n條件：${priceTxt} (${tif})${refDevLine}${lotLine}\n預估${spotAction === 'BUY' ? '實扣' : '實拿'}：${fmtMoney(spotPreview.fees.net_settlement_usd, ccy)}\n\n確定送出委託？`,
        confirmText: largeDeviation ? '已核對偏離，仍要送出' : '確認送出委託',
        tone: isLiveAccount(brokerType) || largeDeviation ? 'danger' : 'warning',
      })
      if (!ok) return
    }
    // P1-10 & P2-6: Exclude BOTH `willQueueForOpen` AND `spotNote` from signature (and persist in sessionStorage)
    // so unmounting/reconnecting or re-entering without typing the optional note STILL reuses the exact same key!
    const spotSig = JSON.stringify([
      brokerType,
      symbol,
      spotAction,
      orderType,
      tif,
      quantity,
      orderType === 'LMT' ? effectiveConfirmPrice : null,
    ])
    const spotSummary = `${verb} ${quantity.toLocaleString()} 股 ${symbol}`
    const spotIdemKey = getOrCreatePendingOrderKey('spot', brokerType, spotSig, 'spot', spotSummary)
    setSpotSubmitting(true)
    try {
      const res = await api.placeSpotOrder(
        {
          symbol,
          action: spotAction,
          order_type: orderType,
          tif,
          quantity,
          limit_price: orderType === 'LMT' ? parsedLimit : null,
          note: spotNote,
          queue_for_open: willQueueForOpen,
        },
        brokerType,
        spotIdemKey
      )
      const ordStatus = (res.order as { status?: string } | undefined)?.status
      const isUnknownOutcome =
        Boolean(res.unknown) ||
        ordStatus === 'unknown' ||
        ordStatus === 'pending_submit' ||
        ordStatus === 'needs_review'
      if (isUnknownOutcome) {
        markPendingOrderUnknown(
          'spot',
          brokerType,
          spotSig,
          spotSummary,
          String(res.message || '委託回應狀態不明，已鎖定待對帳確認'),
          spotIdemKey
        )
        onNotify(
          `⚠️ ${String(
            res.message ||
              `委託回應狀態不明，已鎖定待對帳確認，請先檢查${orderCheckPlace(brokerType)}，切勿重複送單！`
          )}`
        )
      } else {
        clearPendingOrderKey('spot', brokerType, spotSig)
        const reqQ = Number(res.requested_quantity ?? quantity)
        const sentQ = Number(res.sent_quantity ?? quantity)
        const filledQ = Number(res.filled_quantity ?? 0)
        const failedQ = Number(res.failed_quantity ?? Math.max(reqQ - sentQ, 0))
        // Red-team P1-16: TW shares bought today (T+0) are queued for the next trading day's 08:30 exit
        const t1Deferred = Number(res.t1_deferred_quantity ?? 0)
        if (t1Deferred > 0 && !res.queued) {
          onNotify(
            `已送出可即賣部分：賣出 ${Math.max(quantity - t1Deferred, 0).toLocaleString()} 股 ${symbol}；其中 ${t1Deferred.toLocaleString()} 股屬今日買進（T+0），將自動排入次交易日 08:30 出場`
          )
        } else if (res.queued) {
          // Red-team P2-21: the backend's own wait reason / scheduled time (never a hardcoded open time)
          const comp = res.compensation as Partial<QueuedCompensationOrder> | undefined
          onNotify(
            `${isTw ? '已排入預約佇列' : '已排入開盤補償佇列'}：${verb} ${quantity.toLocaleString()} 股 ${symbol}（${queueHintText(
              comp,
              marketSession?.next_rth_exec_tw || (isTw ? '次一交易日 08:30' : '下次開盤'),
              isTw ? 'TW' : 'US'
            )}）`
          )
        } else if (res.partial_failure || res.partially_sent) {
          // P1-6: Never report a partially-sent split order as complete!
          onNotify(
            `⚠️ ${String(
              res.message ||
                `${isTw ? '台股拆單部分送出' : '委託部分送出'}（預計 ${reqQ.toLocaleString()} 股，已送 ${sentQ.toLocaleString()} 股，未送 ${failedQ.toLocaleString()} 股），請至歷史委託核對！`
            )}`
          )
        } else if (Array.isArray(res.blocked) && res.blocked.length > 0 && sentQ === 0) {
          // P1-01: Defense-in-depth — never misreport a blocked zero-sent spot order as submitted!
          const firstBlocked = res.blocked[0] as { reason?: string } | undefined
          onNotify(`委託遭風控閘門攔截未送出：${String(res.message || firstBlocked?.reason || '請檢查券商與資金狀態')}`)
        } else if (ordStatus === 'rejected') {
          onNotify(`⚠️ 委託已遭${brokerWord(brokerType)}拒單，請至歷史委託檢查原因`)
        } else if (ordStatus === 'cancelled') {
          onNotify(`委託已撤銷，請至歷史委託確認狀態`)
        } else if (res.filled && !res.submitted) {
          const splitInfo =
            Number(res.split_legs_count || 0) > 1
              ? `（已自動拆為 ${res.split_legs_count} 筆整股／零股子單一次送齊）`
              : ''
          onNotify(
            `手動${verb} ${quantity.toLocaleString()} 股 ${symbol} 已成交${splitInfo}（${
              spotAction === 'BUY' ? '實扣' : '實拿'
            } ${fmtMoney(spotPreview.fees.net_settlement_usd, ccy)}）`
          )
        } else if (
          res.submitted ||
          ordStatus === 'submitted' ||
          ordStatus === 'partially_filled' ||
          ordStatus === 'cancel_pending'
        ) {
          const partialFillTxt =
            filledQ > 0 ? `（已成交 ${filledQ.toLocaleString()} 股，其餘等待成交）` : '（等待交易所成交回報後入帳）'
          onNotify(
            isPaper
              ? `已掛出模擬限價單：${verb} ${sentQ.toLocaleString()} 股 ${symbol}（待模擬撮合成交）`
              : `已送出委託至券商：${verb} ${sentQ.toLocaleString()} 股 ${symbol}${partialFillTxt}`
          )
        } else if (ordStatus === 'filled') {
          onNotify(
            `手動${verb} ${quantity.toLocaleString()} 股 ${symbol} 已成交（${
              spotAction === 'BUY' ? '實扣' : '實拿'
            } ${fmtMoney(spotPreview.fees.net_settlement_usd, ccy)}）`
          )
        } else {
          onNotify(`已送出委託請求（狀態：${ordStatus || '待確認'}），請至歷史委託確認`)
        }
        setSpotNote('')
        setTargetUsd('')
      }
      await onCompleted()
    } catch (e) {
      if (isDefiniteRejectionError(e)) {
        clearPendingOrderKey('spot', brokerType, spotSig)
        await onCompleted()
        onNotify(`委託失敗：${(e as Error).message}`)
      } else {
        // P1-10 & P1-11: Network drops / timeouts / 5xx have UNKNOWN outcome — keep key in sessionStorage & show persistent warning!
        markPendingOrderUnknown('spot', brokerType, spotSig, spotSummary, (e as Error).message, spotIdemKey)
        await onCompleted()
        onNotify(
          isAmbiguousOrderError(e)
            ? `⚠️ ${(e as Error).message}`
            : `⚠️ 委託結果不明（${(e as Error).message}），切勿重複送單！請先檢查${orderCheckPlace(brokerType)}`
        )
      }
    } finally {
      setSpotSubmitting(false)
    }
  }

  const fees = spotPreview?.fees
  const limitPriceValid = orderType === 'MKT' || (Number.isFinite(parsedLimitVal) && parsedLimitVal > 0)
  const previewIsFresh = Boolean(
    spotPreview && spotPreview.symbol === symbol && spotPreviewSig === currentSpotPreviewSig
  )
  const canSubmitSpot =
    !spotSubmitting &&
    !killSwitch &&
    priceReady &&
    limitPriceValid &&
    quantity > 0 &&
    previewIsFresh &&
    (spotAction === 'BUY' ? spotPreview!.sufficient_funds : spotPreview!.sufficient_shares)

  return (
    <div className="flex h-full flex-col gap-1">
      {/* Main Top Action Card */}
      <div className="flex flex-1 flex-col bg-[#121316]">
        {/* Exact Pionex Top Dual Tab: 現貨機器人 | 現貨交易 */}
        <div className="flex items-center border-b border-[#22252C] px-3">
          <button
            type="button"
            onClick={() => onModeChange('bot')}
            className={`relative mr-5 py-2.5 text-xs font-semibold transition ${
              mode === 'bot' ? 'text-white' : 'text-[#848E9C] hover:text-[#EAECEF]'
            }`}
          >
            {isEtf ? '網格機器人' : '現貨機器人'}
            {mode === 'bot' && (
              <span className="absolute inset-x-0 bottom-0 h-0.5 rounded-full bg-[#F96A24]" />
            )}
          </button>
          <button
            type="button"
            onClick={() => onModeChange('spot')}
            className={`relative py-2.5 text-xs font-semibold transition ${
              mode === 'spot' ? 'text-white' : 'text-[#848E9C] hover:text-[#EAECEF]'
            }`}
          >
            {isEtf ? '手動買賣' : '現貨交易'}
            {mode === 'spot' && (
              <span className="absolute inset-x-0 bottom-0 h-0.5 rounded-full bg-[#F96A24]" />
            )}
          </button>
        </div>

        {/* Body */}
        <div className={isEtf && mode === 'spot' ? 'flex-1' : 'flex-1 overflow-y-auto p-3 pb-24 lg:pb-3'}>
          {mode === 'bot' ? (
            <>
              {/* Quick Strategy Type Switcher for non-ETF stocks (Pionex-style Classic Grid vs Wide Grid Catalog) */}
              {!isEtf && (
                <div className="mb-2.5 grid grid-cols-2 gap-1 rounded-lg bg-[#0B0C0E] p-1">
                  <button
                    type="button"
                    data-testid="bot-tab-classic-grid"
                    onClick={() => setBotStep('classic_grid')}
                    className={`rounded-md py-1.5 text-[11px] font-bold transition ${
                      botStep === 'classic_grid'
                        ? 'bg-[#22252C] text-[#F96A24]'
                        : 'text-[#848E9C] hover:text-white'
                    }`}
                  >
                    普通網格 (Pionex)
                  </button>
                  <button
                    type="button"
                    data-testid="bot-tab-wide-grid"
                    onClick={() => setBotStep(botStep === 'form' ? 'form' : 'catalog')}
                    className={`rounded-md py-1.5 text-[11px] font-bold transition ${
                      botStep !== 'classic_grid'
                        ? 'bg-[#22252C] text-[#F96A24]'
                        : 'text-[#848E9C] hover:text-white'
                    }`}
                  >
                    寬網格／策略列表
                  </button>
                </div>
              )}

              {!isEtf && botStep === 'classic_grid' ? (
                <ClassicGridPanel
                  symbol={symbol}
                  currentPrice={currentPrice}
                  priceReady={priceReady}
                  brokerType={brokerType}
                  pools={pools}
                  stagedBuyReservedUsd={stagedBuyReservedUsd}
                  effectiveFreeCashUsd={effectiveFreeCashUsd}
                  cashBlockActive={cashBlockActive}
                  activeCompSig={activeCompSig}
                  openOrdersCount={openOrdersCount}
                  killSwitch={killSwitch}
                  onOverlayChange={onClassicGridOverlayChange}
                  onCompleted={onCompleted}
                  onNotify={onNotify}
                />
              ) : botStep === 'catalog' ? (
              /* Pionex Right Sidebar Bot Templates List (Exact match to Image 2!) */
              <div className="space-y-2">
                <div className="text-[11px] font-medium text-[#848E9C]">
                  {isEtf ? '自組 ETF 策略機器人' : isTw ? '熱門台股策略機器人' : '熱門美股策略機器人'} · {symbol}
                </div>

                {!isEtf && (
                  <div className="flex items-start justify-between gap-2.5 rounded-lg border border-[#F96A24]/45 bg-[#191513] p-3 transition hover:border-[#F96A24]">
                    <div className="min-w-0 flex-1">
                      <div className="flex flex-wrap items-center gap-1.5">
                        <Grid3X3 className="h-3.5 w-3.5 text-[#F96A24]" />
                        <span className="text-xs font-bold text-white">普通網格（現貨網格）</span>
                        <span className="rounded bg-[#F96A24]/25 px-1.5 py-0.5 text-[9px] font-semibold text-[#F96A24]">
                          Pionex 經典
                        </span>
                      </div>
                      <p className="mt-1 text-[11px] leading-relaxed text-[#B7BDC6]">
                        設定價格區間與等差／等比格數，震盪自動高拋低吸套利，並支援一鍵提取網格套利資金
                      </p>
                    </div>
                    <button
                      type="button"
                      data-testid="open-classic-grid-btn"
                      onClick={() => setBotStep('classic_grid')}
                      className="shrink-0 rounded-md bg-[#F96A24] px-2.5 py-1.5 text-[11px] font-bold text-white transition hover:bg-[#FF7A38]"
                    >
                      創建
                    </button>
                  </div>
                )}

                {[
                  {
                    id: 'wide_grid' as const,
                    title: '寬網格抄底抽水',
                    badge: '策略核心',
                    desc: '倒金字塔 25/31/44 分批抄底，三階停利＋移動停利自動抽水',
                    icon: Layers,
                  },
                  {
                    id: 'deep_martingale' as const,
                    title: '深跌馬丁格爾加碼',
                    badge: '深跌推薦',
                    desc: isEtf
                      ? '立即建首倉，續跌 -10%/-20% 重壓攤平整籃成分股'
                      : isTw
                      ? '針對 0050 / 006208 立即建首倉，續跌 -10%/-20% 重壓攤平'
                      : '針對 SMH / GRID 立即建首倉，續跌 -10%/-20% 重壓攤平',
                    icon: TrendingDown,
                  },
                  {
                    id: 'core_dca' as const,
                    title: isEtf ? '核心 ETF 分批建倉' : '核心個股分批建倉',
                    badge: isEtf ? '長期持有' : isTw ? '2330 / 0050' : 'TSLA / SPCX',
                    desc: isEtf
                      ? '分 3 批逢低買進整籃成分股，不自動清倉、保留長抱彈性'
                      : '分 3 批逢低承接高波動核心股，不自動清倉、保留長抱彈性',
                    icon: Bot,
                  },
                ].map((tpl) => {
                  const Icon = tpl.icon
                  return (
                    <div
                      key={tpl.id}
                      className="flex items-start justify-between gap-2.5 rounded-lg border border-[#22252C] bg-[#16181D] p-3 transition hover:border-[#F96A24]/60"
                    >
                      <div className="min-w-0 flex-1">
                        <div className="flex flex-wrap items-center gap-1.5">
                          <Icon className="h-3.5 w-3.5 text-[#F96A24]" />
                          <span className="text-xs font-bold text-white">{tpl.title}</span>
                          <span className="rounded bg-[#F96A24]/18 px-1.5 py-0.5 text-[9px] font-semibold text-[#F96A24]">
                            {tpl.badge}
                          </span>
                        </div>
                        <p className="mt-1 text-[11px] leading-relaxed text-[#848E9C]">
                          {tpl.desc}
                        </p>
                      </div>
                      <button
                        type="button"
                        onClick={() => openBotTemplate(tpl.id)}
                        className="shrink-0 rounded-md bg-[#22252C] px-2.5 py-1.5 text-[11px] font-semibold text-white transition hover:bg-[#F96A24] hover:text-white"
                      >
                        創建
                      </button>
                    </div>
                  )
                })}

                {onOpenCustomETF && !isEtf && (
                  <div className="flex items-start justify-between gap-2.5 rounded-lg border border-[#F96A24]/35 bg-[#191513] p-3 transition hover:border-[#F96A24]">
                    <div className="min-w-0 flex-1">
                      <div className="flex flex-wrap items-center gap-1.5">
                        <Landmark className="h-3.5 w-3.5 text-[#F96A24]" />
                        <span className="text-xs font-bold text-white">自組主題 ETF</span>
                        <span className="rounded bg-[#F96A24]/25 px-1.5 py-0.5 text-[9px] font-semibold text-[#F96A24]">
                          {isTw ? '台股主題' : '兩黨共識'}
                        </span>
                      </div>
                      <p className="mt-1 text-[11px] leading-relaxed text-[#B7BDC6]">
                        {isTw
                          ? '精選台股半導體、AI 伺服器、高股息、金融主題成分股，一鍵整股＋零股買賣與再平衡'
                          : '精選晶片、國防、電網核能、資安、基建、生技兩黨共識核心公司，直接一鍵整股買賣與再平衡'}
                      </p>
                    </div>
                    <button
                      type="button"
                      onClick={onOpenCustomETF}
                      className="shrink-0 rounded-md bg-[#F96A24] px-2.5 py-1.5 text-[11px] font-bold text-white transition hover:bg-[#FF7A38]"
                    >
                      前往
                    </button>
                  </div>
                )}

                <div className="mt-2 rounded-lg border border-[#22252C] bg-[#0E1013] p-2.5 text-[11px] text-[#848E9C]">
                  {isEtf
                    ? '價格以合成淨值 NAV 計算；觸價自動買進整籃成分股，停利時依目標權重再平衡賣出。'
                    : isTw
                    ? `台股全程以「股」為單位操作；${botExecutionRule('TW')}。`
                    : brokerType === 'ibkr' || isPaper
                    ? `${botExecutionRule('US')}。`
                    : '軟體觸價不佔用永豐複委託圈存額度；觸價直接自動掛單。'}
                </div>
              </div>
            ) : (
              /* Compact Inline Bot Creation Form (updates Left Chart & Middle Depth Live!) */
              <div className="space-y-3 text-xs">
                <div className="flex items-center justify-between">
                  <button
                    type="button"
                    onClick={() => setBotStep('catalog')}
                    className="inline-flex items-center gap-1 text-[11px] text-[#848E9C] hover:text-white"
                  >
                    <ArrowLeft className="h-3.5 w-3.5" /> 返回列表
                  </button>
                  <span className="font-mono-num text-xs font-bold text-[#F96A24]">
                    {symbol} · {strategyType === 'wide_grid' ? '寬網格抽水' : '核心分批'}
                  </span>
                </div>

                {/* Budget */}
                <div>
                  <div className="mb-1 flex justify-between text-[11px]">
                    <span className="text-[#848E9C]">總投入額度 ({ccy})</span>
                    <span className="font-mono-num text-[#848E9C]">
                      ≈ {fmtAltMoney(budgetUsd, ccy, fxRate)}
                    </span>
                  </div>
                  <input
                    type="number"
                    min={isTw ? 1000 : 500}
                    step={isTw ? 10000 : 500}
                    value={budgetUsd}
                    onChange={(e) =>
                      setBudgetUsd(Math.max(isTw ? 1000 : 500, Number(e.target.value) || 0))
                    }
                    className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 font-mono-num text-sm font-bold text-white focus:border-[#F96A24] focus:outline-none"
                  />
                  <div className="mt-1.5 grid grid-cols-3 gap-1">
                    {(isTw
                      ? [
                          ['NT$5萬', 50000],
                          ['NT$15萬', 150000],
                          ['NT$30萬', 300000],
                        ]
                      : [
                          ['$7,709', 7709],
                          ['$19,272', 19272],
                          ['$38,544', 38544],
                        ]
                    ).map(([lbl, val]) => (
                      <button
                        key={String(lbl)}
                        type="button"
                        onClick={() => setBudgetUsd(Number(val))}
                        className="rounded bg-[#1B1D22] py-1 font-mono-num text-[10px] text-[#B7BDC6] hover:bg-[#2B2F36] hover:text-white"
                      >
                        {lbl}
                      </button>
                    ))}
                  </div>
                </div>

                {/* Anchor Mode */}
                <div className="grid grid-cols-2 gap-1.5">
                  <button
                    type="button"
                    onClick={() => {
                      setAnchorMode('deep_dip')
                      setD1(0)
                      setD2(10)
                      setD3(20)
                    }}
                    className={`rounded-lg border py-1.5 text-[11px] font-semibold ${
                      anchorMode === 'deep_dip'
                        ? 'border-[#00B578] bg-[#00B578]/15 text-[#00B578]'
                        : 'border-[#22252C] bg-[#1B1D22] text-[#848E9C]'
                    }`}
                  >
                    深跌階梯加碼
                  </button>
                  <button
                    type="button"
                    onClick={() => {
                      setAnchorMode('swing_high')
                      setD1(6)
                      setD2(13)
                      setD3(21)
                    }}
                    className={`rounded-lg border py-1.5 text-[11px] font-semibold ${
                      anchorMode === 'swing_high'
                        ? 'border-[#00B578] bg-[#00B578]/15 text-[#00B578]'
                        : 'border-[#22252C] bg-[#1B1D22] text-[#848E9C]'
                    }`}
                  >
                    52W 高點回檔
                  </button>
                </div>

                {anchorMode === 'swing_high' && !isEtf && (
                  <div className="rounded-lg bg-[#0E1013] p-2">
                    <div className="mb-1 flex items-center justify-between text-[10px]">
                      <span className="text-[#848E9C]">參考高點（選填，留空自動抓 52W 高點）</span>
                      {manualRefHigh && (
                        <button
                          type="button"
                          onClick={() => setManualRefHigh('')}
                          className="text-[#F96A24] hover:underline"
                        >
                          清除
                        </button>
                      )}
                    </div>
                    <input
                      type="number"
                      min={0}
                      step="any"
                      placeholder={
                        priceReady && currentPrice > 0
                          ? `留空自動抓 52W（現價 ${fmtPrice(currentPrice, ccy)}）`
                          : '留空自動抓 52W 高點'
                      }
                      value={manualRefHigh}
                      onChange={(e) => setManualRefHigh(e.target.value)}
                      className="w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-2 py-1 font-mono-num text-[11px] text-white placeholder:text-[#5E6673] focus:border-[#00B578] focus:outline-none"
                    />
                  </div>
                )}

                {/* 3 Tranches Compact Grid */}
                <div className="grid grid-cols-3 gap-1.5 rounded-lg bg-[#0E1013] p-2">
                  {[
                    { idx: 1, w: w1, setW: setW1, d: d1, setD: setD1 },
                    { idx: 2, w: w2, setW: setW2, d: d2, setD: setD2 },
                    { idx: 3, w: w3, setW: setW3, d: d3, setD: setD3 },
                  ].map((c) => (
                    <div key={c.idx} className="space-y-1">
                      <div className="text-[10px] text-[#848E9C]">B{c.idx} 權重/跌幅</div>
                      <input
                        type="number"
                        value={c.w}
                        onChange={(e) => c.setW(Number(e.target.value) || 0)}
                        className="w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-1.5 py-1 font-mono-num text-[11px] text-white"
                      />
                      <input
                        type="number"
                        value={c.d}
                        onChange={(e) => c.setD(Number(e.target.value) || 0)}
                        className="w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-1.5 py-1 font-mono-num text-[11px] text-[#00B578]"
                      />
                    </div>
                  ))}
                </div>

                {/* Take-Profit + Skim (Wide Grid only) */}
                {strategyType === 'wide_grid' && (
                  <div className="space-y-2 rounded-lg bg-[#0E1013] p-2">
                    <div className="grid grid-cols-3 gap-1.5">
                      <label>
                        <span className="text-[10px] text-[#848E9C]">TP1 +%</span>
                        <input
                          type="number"
                          value={tp1}
                          onChange={(e) => setTp1(Number(e.target.value) || 15)}
                          className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-1.5 py-1 font-mono-num text-[11px] text-[#F96A24]"
                        />
                      </label>
                      <label>
                        <span className="text-[10px] text-[#848E9C]">TP2 +%</span>
                        <input
                          type="number"
                          value={tp2}
                          onChange={(e) => setTp2(Number(e.target.value) || 30)}
                          className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-1.5 py-1 font-mono-num text-[11px] text-[#F96A24]"
                        />
                      </label>
                      <label>
                        <span className="text-[10px] text-[#848E9C]">移動 -%</span>
                        <input
                          type="number"
                          value={trailingStop}
                          onChange={(e) => setTrailingStop(Number(e.target.value) || 9)}
                          className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-1.5 py-1 font-mono-num text-[11px] text-purple-400"
                        />
                      </label>
                    </div>
                    <div>
                      <div className="flex justify-between text-[10px]">
                        <span className="text-[#848E9C]">利潤抽水比例</span>
                        <span className="font-mono-num font-bold text-[#F96A24]">{skimRatio}%</span>
                      </div>
                      <input
                        type="range"
                        min={0}
                        max={100}
                        step={10}
                        value={skimRatio}
                        onChange={(e) => setSkimRatio(Number(e.target.value))}
                        className="grid-slider mt-1 w-full"
                      />
                    </div>
                  </div>
                )}

                {anchorMode === 'deep_dip' && (
                  <label className="flex cursor-pointer items-center gap-2 text-[11px] text-[#B7BDC6]">
                    <input
                      type="checkbox"
                      checked={immediateT1}
                      onChange={(e) => setImmediateT1(e.target.checked)}
                      className="accent-[#F96A24]"
                    />
                    建立後立即送出第 1 批（{w1}%）底倉委託
                  </label>
                )}

                {/* Unchecking the box above does NOT prevent an immediate buy when a tranche is already triggered */}
                {botPreviewErr && (
                  <div className="rounded-lg border border-[#F23645]/50 bg-[#2A1014] px-2.5 py-2 text-[11px] text-[#FF8A93]">
                    無法試算：{botPreviewErr}（每 15 秒自動重試）
                  </div>
                )}
                {etfBudgetShort && botPreview ? (
                  <div className="space-y-1.5 rounded-lg border border-[#F23645]/50 bg-[#2A1014] px-2.5 py-2 text-[11px] text-[#FF8A93]">
                    <div className="font-semibold">
                      預算不足：每一批都必須買得起每檔成分股至少 1 股
                    </div>
                    <div className="max-h-32 space-y-0.5 overflow-y-auto font-mono-num text-[10px]">
                      {(botPreview.budget_shortfalls || []).map((s) => (
                        <div
                          key={`${s.tranche_index}-${s.symbol}`}
                          className="flex items-center justify-between gap-2"
                        >
                          <span className="min-w-0 truncate">
                            B{s.tranche_index} {s.symbol} {s.name_zh}
                          </span>
                          <span className="shrink-0">
                            分到 {fmtMoney(s.leg_budget_usd, ccy)}／1 股需 {fmtMoney(s.one_share_cost_usd, ccy)}
                          </span>
                        </div>
                      ))}
                    </div>
                    {(botPreview.min_budget_usd ?? 0) > 0 ? (
                      <button
                        type="button"
                        onClick={() => setBudgetUsd(botPreview.min_budget_usd ?? budgetUsd)}
                        className="w-full rounded-md bg-[#F96A24] py-1.5 text-[11px] font-bold text-white hover:bg-[#FF7A38]"
                      >
                        帶入最低預算 {fmtMoney(botPreview.min_budget_usd ?? 0, ccy)}
                      </button>
                    ) : (
                      <div>{botPreview.untradable_reason}</div>
                    )}
                  </div>
                ) : botPreview?.untradable_reason ? (
                  <div className="rounded-lg border border-[#F23645]/50 bg-[#2A1014] px-2.5 py-2 text-[11px] text-[#FF8A93]">
                    {botPreview.untradable_reason}
                  </div>
                ) : botPreview &&
                  botPreview.immediate_tranches.length > (anchorMode === 'deep_dip' && immediateT1 ? 1 : 0) ? (
                  <div className="rounded-lg border border-amber-500/45 bg-amber-950/50 px-2.5 py-2 text-[11px] text-amber-100">
                    現價已觸及第 {botPreview.immediate_tranches.join('、')} 批買點，建立後盤中會直接買進約{' '}
                    {fmtMoney(botPreview.immediate_cost_usd, ccy)}。想等回檔再買，請調高對應批次的跌幅。
                  </div>
                ) : null}

                {/* Compact Whole-Share Anti-Error Summary */}
                {botPreview && (
                  <div className="rounded-lg border border-[#22252C] bg-[#0E1013] p-2.5 font-mono-num text-[11px]">
                    <div className="mb-1 flex items-center gap-1 text-[10px] font-semibold text-[#00B578]">
                      <Calculator className="h-3 w-3" /> {isTw ? '股數試算（整股＋零股）' : brokerType === 'ibkr' ? '整股防呆試算' : '永豐整股防呆試算'}
                    </div>
                    <div className="flex justify-between text-[#848E9C]">
                      <span>三批合計股數</span>
                      <span className="text-white">{botPreview.total_planned_shares} 股</span>
                    </div>
                    {isEtf &&
                      botPreview.tranches.map((t) => (
                        <EtfBasketLegs
                          key={t.index}
                          legs={t.etf_legs || []}
                          currency={ccy}
                          summary={`B${t.index} NAV ${t.trigger_price.toFixed(2)} · ${t.planned_shares} 股 · 約 ${fmtMoney(sumLegCost(t.etf_legs), ccy, 0)}`}
                        />
                      ))}
                    <div className="flex justify-between text-[#848E9C]">
                      <span>滿倉均價 / 總費</span>
                      <span className="text-[#EAECEF]">
                        {navText(botPreview.blended_avg_cost_all_filled)} /{' '}
                        {fmtMoney(botPreview.total_estimated_fee_usd, ccy)}
                      </span>
                    </div>
                  </div>
                )}

                <button
                  type="button"
                  disabled={
                    killSwitch ||
                    botSubmitting ||
                    Boolean(botPreview?.untradable_reason) ||
                    (isEtf && (!etfPreviewFresh || etfBudgetShort))
                  }
                  onClick={handleCreateBot}
                  className={`flex w-full items-center justify-center gap-1.5 rounded-lg py-2.5 text-xs font-bold text-white transition disabled:opacity-50 ${
                    killSwitch ? 'bg-[#F23645]' : 'bg-[#F96A24] hover:bg-[#FF7A38]'
                  }`}
                >
                  <Rocket className="h-3.5 w-3.5" />
                  {killSwitch ? '急停開啟中，禁止建立機器人' : botSubmitting ? '建立中...' : `創建 ${symbol} 機器人`}
                </button>
              </div>
            )}
            </>
          ) : isEtf ? (
            etfManualPanel
          ) : (
            /* ---------- Tab 2: Pionex Spot Manual Buy/Sell Order Ticket ---------- */
            <div className="space-y-3 text-xs">
              {/* BUY / SELL Switch */}
              <div className="grid grid-cols-2 gap-1 rounded-lg bg-[#0B0C0E] p-1">
                <button
                  type="button"
                  onClick={() => {
                    setSpotAction('BUY')
                    setTargetUsd('')
                  }}
                  className={`rounded-md py-2 text-xs font-bold transition ${
                    spotAction === 'BUY' ? colors.upSolid : 'text-[#848E9C] hover:text-white'
                  }`}
                >
                  買進 {symbol}
                </button>
                <button
                  type="button"
                  onClick={() => {
                    setSpotAction('SELL')
                    setTargetUsd('')
                    if (heldPos && quantity > heldPos.shares) setQuantity(heldPos.shares)
                  }}
                  className={`rounded-md py-2 text-xs font-bold transition ${
                    spotAction === 'SELL' ? colors.downSolid : 'text-[#848E9C] hover:text-white'
                  }`}
                >
                  賣出 {symbol}
                </button>
              </div>

              {/* Order Type & TIF */}
              <div className="flex items-center justify-between gap-2">
                <div className="flex gap-1">
                  {(['LMT', 'MKT'] as const).map((t) => {
                    const mktBlocked =
                      t === 'MKT' &&
                      isUsShioaji && spotAction === 'BUY' && !willQueueForOpen
                    return (
                      <button
                        key={t}
                        type="button"
                        disabled={mktBlocked}
                        title={
                          mktBlocked
                            ? '盤中永豐美股買單僅支援限價 (LMT)；未開盤時可預約開盤市價單'
                            : t === 'MKT' && willQueueForOpen
                            ? '未開盤預約市價單：開盤後自動以當時最佳價（保護限價＋自動追價）成交'
                            : t === 'MKT' && isTw && !isTwCommonMultiple
                            ? '台股零股／整零混合市價：零股部分自動轉保護性限價 ROD（不會無上限追價）'
                            : undefined
                        }
                        onClick={() => setOrderType(t)}
                        className={`rounded px-2.5 py-1 text-[11px] font-semibold disabled:cursor-not-allowed disabled:opacity-35 ${
                          orderType === t
                            ? 'bg-[#22252C] text-white'
                            : 'text-[#848E9C] hover:text-white'
                        }`}
                      >
                        {t === 'LMT' ? '限價單' : '市價單'}
                      </button>
                    )
                  })}
                </div>
                <div className="flex gap-1">
                  {(isTw ? (['ROD', 'IOC', 'FOK'] as const) : (['DAY', 'ATC'] as const)).map((c) => {
                    const tifBlocked = isTw
                      ? (c === 'IOC' || c === 'FOK') && !isTwCommonMultiple
                      : isUsShioaji && orderType === 'MKT' && c === 'ATC'
                    return (
                      <button
                        key={c}
                        type="button"
                        disabled={tifBlocked}
                        title={
                          tifBlocked
                            ? isTw
                              ? `${c} 僅支援 1,000 股整數倍；零股或整零混合請使用 ROD`
                              : '市價單不支援收盤 (ATC)'
                            : undefined
                        }
                        onClick={() => setTif(c)}
                        className={`rounded px-2 py-1 font-mono-num text-[10px] font-semibold disabled:cursor-not-allowed disabled:opacity-35 ${
                          tif === c ? 'bg-[#22252C] text-[#F96A24]' : 'text-[#848E9C]'
                        }`}
                      >
                        {c}
                      </button>
                    )
                  })}
                </div>
              </div>

              {isTw && (
                <div className="rounded bg-[#16181D] px-2 py-1 text-[10px] leading-relaxed text-[#848E9C]">
                  {orderType === 'MKT' && willQueueForOpen
                    ? '未開盤預約市價單：09:00 首筆真實成交後，依即時盤口與開盤價以保護性限價 ROD 自動成交，未成交將自動撤舊單追價至成交'
                    : orderType === 'MKT' && !isTwCommonMultiple
                    ? '零股／整零混合市價：整股照市價送出，零股自動轉保護性限價 ROD（買不高於參考價 +1.5%、賣不低於 -1%，且不超出漲跌停）'
                    : orderType === 'LMT'
                    ? '限價超出今日漲跌停時不會被拒：自動排入跨日佇列，價格進入漲跌停範圍當日 08:30 起掛出（最長 30 個交易日）'
                    : '收盤競價時段市價單自動轉為限價單'}
                </div>
              )}

              {!isTw && orderType === 'MKT' && willQueueForOpen && (
                <div className="rounded bg-[#16181D] px-2 py-1 text-[10px] leading-relaxed text-[#848E9C]">
                  {isUsShioaji
                    ? '未開盤預約市價單：開盤後自動改以當時最佳可成交保護限價送出（符合永豐美股複委託規則），未成交將於盤中自動調價力求最佳成交價'
                    : '未開盤預約市價單：開盤後自動以當時最佳可成交保護限價送出，未成交將於盤中自動調價力求最佳成交價'}
                </div>
              )}

              {/* Price Input */}
              <div>
                <div className="mb-1 flex items-center justify-between text-[11px]">
                  <span className="text-[#848E9C]">價格 ({ccy})</span>
                  {orderType === 'LMT' && (
                    <button
                      type="button"
                      disabled={!priceReady || currentPrice <= 0}
                      onClick={() => {
                        if (priceReady && currentPrice > 0) {
                          setLimitPrice(currentPrice.toFixed(2))
                        }
                      }}
                      className="font-mono-num text-[10px] text-[#F96A24] hover:underline disabled:cursor-not-allowed disabled:text-[#5E6673] disabled:no-underline"
                    >
                      {priceReady && currentPrice > 0
                        ? `帶入現價 ${fmtPrice(currentPrice, ccy)}`
                        : '帶入現價 —'}
                    </button>
                  )}
                </div>
                <input
                  type="number"
                  step="0.01"
                  disabled={orderType === 'MKT'}
                  value={
                    orderType === 'MKT'
                      ? priceReady && currentPrice > 0
                        ? currentPrice.toFixed(2)
                        : ''
                      : limitPrice
                  }
                  onChange={(e) => setLimitPrice(e.target.value)}
                  className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 font-mono-num text-sm font-bold text-white focus:border-[#F96A24] focus:outline-none disabled:opacity-60"
                />
              </div>

              {/* Dual Input: Whole Shares + Target Amount Converter */}
              <div className="grid grid-cols-2 gap-2">
                <label>
                  <span className="text-[11px] text-[#848E9C]">
                    {isTw ? '股數（以股為單位）' : '股數 (整股)'}
                  </span>
                  <input
                    type="number"
                    min={0}
                    step={1}
                    value={quantity}
                    onChange={(e) => {
                      setQuantity(Math.max(0, Math.floor(Number(e.target.value) || 0)))
                      setTargetUsd('')
                    }}
                    className="mt-1 w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-2.5 py-2 font-mono-num text-sm font-bold text-white focus:border-[#F96A24] focus:outline-none"
                  />
                </label>
                <label>
                  <span className="text-[11px] text-[#848E9C]">
                    {isTw ? '目標台幣反推' : '目標美元反推'}
                  </span>
                  <input
                    type="number"
                    min={0}
                    step={isTw ? 10000 : 500}
                    value={targetUsd}
                    onChange={(e) => handleUsdToShares(e.target.value)}
                    placeholder={
                      fees
                        ? fees.gross_order_value_usd.toFixed(0)
                        : isTw
                        ? '如 50000'
                        : '如 5000'
                    }
                    className="mt-1 w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-2.5 py-2 font-mono-num text-sm text-[#F96A24] placeholder:text-[#5E6673] focus:border-[#F96A24] focus:outline-none"
                  />
                </label>
              </div>

              {/* Quick % Chips */}
              <div className="grid grid-cols-4 gap-1">
                {[25, 50, 75, 100].map((pct) => (
                  <button
                    key={pct}
                    type="button"
                    onClick={() => applyPct(pct)}
                    className="rounded bg-[#1B1D22] py-1 font-mono-num text-[10px] font-medium text-[#B7BDC6] hover:bg-[#2B2F36] hover:text-white"
                  >
                    {pct}%
                  </button>
                ))}
              </div>

              <div className="flex items-center justify-between text-[11px] text-[#848E9C]">
                <span>
                  {spotAction === 'BUY'
                    ? isTw
                      ? '實際可下單自由台幣'
                      : '實際可下單自由美元'
                    : `可賣手動持倉 ${symbol}`}
                </span>
                <span className="font-mono-num text-[#EAECEF]">
                  {spotAction === 'BUY'
                    ? cashBlockActive
                      ? `${fmtMoney(0, ccy)}（待餘額驗證或對齊）`
                      : `${fmtMoney(
                          spotPreview?.broker_cash_usd ??
                            resolveEffectiveFreeCash({
                              brokerCashUsd: pools.broker_cash_usd,
                              stagedBuyReservedUsd,
                              effectiveFreeCashUsd,
                              cashBlockActive,
                            }),
                          ccy
                        )} (${(spotPreview?.max_buyable_shares ?? 0).toLocaleString()}股)`
                    : `${(spotPreview?.held_shares ?? 0).toLocaleString()} 股`}
                </span>
              </div>
              {spotAction === 'BUY' && Number(spotPreview?.active_bots_reserve_usd ?? 0) > 0 && (
                <div
                  className={`flex items-center justify-between rounded px-2 py-1 text-[10px] ${
                    spotPreview?.protect_active_bot_reserve !== false
                      ? 'border border-emerald-500/25 bg-emerald-500/8 text-emerald-300'
                      : 'border border-amber-500/25 bg-amber-500/8 text-amber-300'
                  }`}
                >
                  <span>
                    {spotPreview?.protect_active_bot_reserve !== false
                      ? '🛡️ 已預留運行中機器人網格資金'
                      : '⚠️ 網格預備金保護已關閉（未鎖定）'}
                  </span>
                  <span className="font-mono-num font-semibold">
                    {fmtMoney(Number(spotPreview?.active_bots_reserve_usd ?? 0), ccy)}
                  </span>
                </div>
              )}

              {/* Full Pre-Trade Value + Fees + Minimum-Cost TW Lot Combination Card */}
              <div className="rounded-lg border border-[#22252C] bg-[#0E1013] p-2.5 space-y-1.5">
                <div className="flex items-baseline justify-between border-b border-[#22252C] pb-2">
                  <span className="text-[11px] text-[#B7BDC6]">
                    {isTw ? '下單台幣價值' : '下單美元價值'}
                  </span>
                  <div className="text-right font-mono-num">
                    <div className="text-sm font-bold text-white">
                      {fmtMoney(fees?.gross_order_value_usd ?? 0, ccy)}
                    </div>
                    <div className="text-[10px] text-[#848E9C]">
                      ≈ {fmtAltMoney(fees?.gross_order_value_usd ?? 0, ccy, fxRate)}
                    </div>
                  </div>
                </div>

                {isTw && fees?.tw_lot_summary_zh && (
                  <div className="flex items-start justify-between gap-1.5 rounded-md border border-[#00B578]/30 bg-[#0D1A15] px-2 py-1.5 text-[10px]">
                    <span className="text-[#7BE3B7] leading-snug">
                      ✨ <strong>整股＋零股委託：</strong>
                      {fees.tw_lot_summary_zh}
                    </span>
                  </div>
                )}

                <div className="flex justify-between text-[11px] text-[#848E9C]">
                  <span className="flex items-center gap-1">
                    <Receipt className="h-3 w-3" /> {brokerType === 'ibkr' ? 'IBKR 手續費' : isPaper ? '模擬手續費' : '永豐手續費'} (
                    {fees?.applied_fee_rate_pct ?? (isTw ? 0.0285 : 0.08)}%)
                  </span>
                  <span
                    className={`font-mono-num ${
                      fees?.is_overflow_rate ? 'font-bold text-[#F23645]' : 'text-[#EAECEF]'
                    }`}
                  >
                    {fmtMoney(fees?.commission_usd ?? 0, ccy)}
                  </span>
                </div>

                {spotAction === 'SELL' && (
                  <div className="flex justify-between text-[11px] text-[#848E9C]">
                    <span>{isTw ? '台股證交稅' : '美國賣出規費 (TAF＋SEC)'}</span>
                    <span className="font-mono-num text-[#EAECEF]">
                      {isTw
                        ? fmtMoney(fees?.tax_usd ?? 0, ccy)
                        : fmtMoney((fees?.taf_fee_usd ?? 0) + (fees?.sec_fee_usd ?? 0), ccy)}
                    </span>
                  </div>
                )}

                <div className="flex items-center justify-between rounded-md bg-[#16181D] px-2.5 py-2">
                  <span className="flex items-center gap-1 text-[11px] font-semibold text-white">
                    {spotAction === 'BUY' ? (
                      <>
                        <ArrowUpRight className="h-3.5 w-3.5 text-[#F23645]" /> 預計實扣（出去）
                      </>
                    ) : (
                      <>
                        <ArrowDownLeft className="h-3.5 w-3.5 text-[#00B578]" /> 預計實拿（回來）
                      </>
                    )}
                  </span>
                  <span
                    className={`font-mono-num text-sm font-bold ${
                      spotAction === 'BUY' ? 'text-[#F96A24]' : 'text-[#00B578]'
                    }`}
                  >
                    {spotAction === 'BUY' ? '-' : '+'}
                    {fmtMoney(fees?.net_settlement_usd ?? 0, ccy)}
                  </span>
                </div>

                {spotAction === 'SELL' &&
                  spotPreview?.estimated_realized_pnl_usd !== null &&
                  spotPreview?.estimated_realized_pnl_usd !== undefined && (
                    <div className="flex justify-between font-mono-num text-[11px] text-[#848E9C]">
                      <span>預估扣費已實現損益</span>
                      <span className={`font-bold ${colors.pnlText(spotPreview.estimated_realized_pnl_usd)}`}>
                        {fmtSignedMoney(spotPreview.estimated_realized_pnl_usd, ccy)}
                      </span>
                    </div>
                  )}

                {fees?.warning && (
                  <div className="flex items-start gap-1.5 rounded bg-[#F96A24]/12 p-2 text-[10px] text-[#F96A24]">
                    <AlertTriangle className="mt-0.5 h-3 w-3 shrink-0" />
                    <span>{fees.warning}</span>
                  </div>
                )}
              </div>

              {/* Off-Hours 23h -> SinoPac RTH Open Compensation Switch */}
              {(isOffHours || isTwPreopenMkt) && (
                <label className="flex cursor-pointer items-start gap-2 rounded-lg border border-amber-500/35 bg-amber-500/8 p-2 text-[11px]">
                  <input
                    type="checkbox"
                    checked={willQueueForOpen}
                    disabled={forceQueueOffHours}
                    onChange={(e) => setQueueForOpen(e.target.checked)}
                    className="mt-0.5 accent-[#F96A24]"
                  />
                  <div className="min-w-0 flex-1">
                    <div className="flex items-center gap-1 font-semibold text-amber-300">
                      <Clock className="h-3 w-3 shrink-0" />
                      {orderType === 'MKT'
                        ? `排隊待 ${isTwPreopenMkt ? '今日 09:00 首筆成交後' : marketSession?.next_rth_exec_tw} 以開盤最佳價成交`
                        : `排隊待 ${marketSession?.next_rth_exec_tw} ${isTw ? '起掛 ROD' : '開盤補償送單'}`}
                    </div>
                    <div className="mt-0.5 text-[10px] text-[#848E9C]">
                      {orderType === 'MKT'
                        ? spotAction === 'BUY'
                          ? forceQueueOffHours
                            ? '未開盤預約市價買進：開盤後自動以當時最佳價（保護限價）成交，未成交自動追價；若開盤價走高超過可用現金將自動縮減股數防違約'
                            : `勾選測試開盤市價最佳買進（開盤自動以保護限價＋追價成交）；未勾選${isPaper ? '於模擬盤立即成交' : '將直接送出'}`
                          : forceQueueOffHours
                          ? '未開盤預約市價賣出：開盤後自動以當時最佳價（保護限價）賣出，未成交自動調價至成交'
                          : `勾選測試開盤市價最佳賣出（開盤自動以保護限價＋調價賣出）；未勾選${isPaper ? '於模擬盤立即成交' : '將直接送出'}`
                        : spotAction === 'BUY'
                        ? forceQueueOffHours
                          ? `盤外預約買進：${isTw ? queuedExecution('TW', { isPaper }) : '美股開盤後送出'}，價格上限 +${maxBuyGapChasePct}%；跳空時掛在上限等回落，未成交每日續掛最長 30 個交易日`
                          : `勾選測試買進預約（上限 +${maxBuyGapChasePct}%，跳空不撤單）；未勾選${isPaper ? '於模擬盤立即成交' : '將直接送出'}`
                        : forceQueueOffHours
                        ? `盤外預約限價賣出：開盤高於限價賣更高；低於限價則掛在原限價續等反彈，未成交每日續掛最長 30 個交易日`
                        : `勾選測試賣出限價保護（低於限價絕不降價賤賣）；未勾選${isPaper ? '於模擬盤立即成交' : '將直接送出'}`}
                    </div>
                  </div>
                </label>
              )}

              {spotAction === 'SELL' && isTw && Number(spotPreview?.t1_deferred_quantity ?? 0) > 0 && quantity > 0 && (
                <div className="flex items-start gap-1.5 rounded bg-amber-500/12 px-2.5 py-1.5 text-[11px] text-amber-300">
                  <Clock className="mt-0.5 h-3 w-3 shrink-0" />
                  <span>
                    其中 {Number(spotPreview?.t1_deferred_quantity ?? 0).toLocaleString()} 股屬今日買進（T+0），將自動排入次交易日
                    08:30 出場；其餘 {Math.max(quantity - Number(spotPreview?.t1_deferred_quantity ?? 0), 0).toLocaleString()} 股立即送出
                  </span>
                </div>
              )}

              {killSwitch && (
                <div className="flex items-center gap-1.5 rounded bg-[#F23645]/15 px-2.5 py-1.5 text-[11px] text-[#F23645]">
                  <ShieldAlert className="h-3.5 w-3.5" /> 全域急停開啟中
                </div>
              )}

              {!killSwitch &&
                spotAction === 'BUY' &&
                spotPreview &&
                !spotPreview.sufficient_funds &&
                quantity > 0 && (
                  <div className="space-y-1.5 rounded bg-[#F23645]/15 px-2.5 py-1.5 text-[11px] text-[#FF8A93]">
                    <div>
                      🛡️{' '}
                      {spotPreview.anti_default_block_reason ||
                        `${cashPoolLabel(brokerType)}有效可用${isTw ? '台幣' : '美元'}不足（需 ${fmtMoney(fees?.net_settlement_usd ?? 0, ccy)}，可用 ${fmtMoney(spotPreview.effective_free_cash_usd ?? spotPreview.broker_cash_usd, ccy)}）`}
                    </div>
                    {spotPreview.anti_default_block_code === 'cash_mismatch' &&
                      isLiveAccount(brokerType) &&
                      onOpenCashDeficitAck && (
                        <button
                          type="button"
                          onClick={onOpenCashDeficitAck}
                          className="inline-flex items-center gap-1 rounded bg-[#F96A24] px-2.5 py-1 text-[11px] font-bold text-white hover:bg-[#FF7A38]"
                        >
                          填寫原因並解除警示（如：轉出資金）
                        </button>
                      )}
                  </div>
                )}

              {!killSwitch &&
                !spotPreview &&
                spotPreviewErr &&
                validInputsForPoll && (
                  <div className="space-y-1.5 rounded bg-[#F23645]/15 px-2.5 py-1.5 text-[11px] text-[#FF8A93]">
                    <div>⚠️ 無法完成委託試算：{spotPreviewErr}（系統每 15 秒自動重試）</div>
                    <div className="flex flex-wrap items-center gap-1.5">
                      <button
                        type="button"
                        onClick={() => setPreviewRefreshTick((t) => t + 1)}
                        className="rounded bg-[#2B3139] px-2.5 py-1 text-[11px] font-semibold text-white hover:bg-[#3A424D]"
                      >
                        立即重新試算
                      </button>
                      {orderType === 'MKT' && spotPreviewErr.includes('限價') && (
                        <button
                          type="button"
                          onClick={() => setOrderType('LMT')}
                          className="rounded bg-[#F96A24] px-2.5 py-1 text-[11px] font-bold text-white hover:bg-[#FF7A38]"
                        >
                          改用限價單
                        </button>
                      )}
                    </div>
                  </div>
                )}

              <button
                type="button"
                disabled={!canSubmitSpot}
                onClick={handlePlaceSpot}
                className={`w-full rounded-lg py-2.5 text-xs font-bold transition disabled:cursor-not-allowed disabled:opacity-40 ${
                  willQueueForOpen
                    ? 'bg-[#F96A24] text-white hover:bg-[#FF7A38]'
                    : spotAction === 'BUY'
                    ? colors.upSolid
                    : colors.downSolid
                }`}
              >
                {spotSubmitting
                  ? '處理中...'
                  : willQueueForOpen && orderType === 'MKT'
                  ? `預約開盤市價：${spotAction === 'BUY' ? '買進' : '賣出'} ${quantity.toLocaleString()} 股 ${symbol}（開盤後以最佳價成交）`
                  : willQueueForOpen
                  ? `預約開盤補償：${spotAction === 'BUY' ? '買進' : '賣出'} ${quantity.toLocaleString()} 股 ${symbol}（${
                      marketSession?.next_rth_exec_tw || (isTw ? '次一交易日 08:30' : '下次開盤')
                    }）`
                  : spotAction === 'BUY'
                  ? `買進 ${quantity.toLocaleString()} 股 ${symbol}（實扣 ${fmtMoney(fees?.net_settlement_usd ?? 0, ccy)}）`
                  : `賣出 ${quantity.toLocaleString()} 股 ${symbol}（實拿 ${fmtMoney(fees?.net_settlement_usd ?? 0, ccy)}）`}
              </button>
            </div>
          )}
        </div>
      </div>

      {/* Exact Pionex Bottom-Right "主帳戶" Panel (Images 1 & 2) */}
      {showMainAccountFooter && !(isEtf && mode === 'spot') && (
        <div className="bg-[#121316] p-3">
          <div className="mb-2 flex items-center justify-between">
            <span className="text-xs font-semibold text-white">主帳戶</span>
            <span className="font-mono-num text-[10px] text-[#848E9C]">
              {isTw ? 'TWD (NT$)' : 'USD / NT$'}
            </span>
          </div>
          <div className="space-y-1.5 font-mono-num text-xs">
            <div className="flex items-center justify-between">
              <span className="text-[11px] text-[#848E9C]">
                {isSimAccount(brokerType) ? '模擬可下單自由現金' : '實際可下單自由現金'}
              </span>
              <span className="font-bold text-[#00B578]">
                {cashBlockActive
                  ? `${fmtMoney(0, ccy)}（暫停買進）`
                  : fmtMoney(
                      resolveEffectiveFreeCash({
                        brokerCashUsd: pools.broker_cash_usd,
                        stagedBuyReservedUsd,
                        effectiveFreeCashUsd,
                        cashBlockActive,
                      }),
                      ccy
                    )}
              </span>
            </div>
            <div className="flex items-center justify-between">
              <span className="text-[11px] text-[#848E9C]">{isTw ? 'ROD 掛單佔用資金' : brokerType === 'ibkr' || isPaper ? '預掛佔用購買力' : '預掛佔用圈存'}</span>
              <span
                className={`text-[11px] font-semibold ${
                  stagedBuyReservedUsd > 0 ? 'text-[#F96A24]' : 'text-[#5E6673]'
                }`}
              >
                {stagedBuyReservedUsd > 0
                  ? fmtMoney(stagedBuyReservedUsd, ccy)
                  : isTw
                  ? 'NT$0（未卡資金）'
                  : '$0.00（未卡資金）'}
              </span>
            </div>
            <div className="flex items-center justify-between">
              <span className="text-[11px] text-[#848E9C]">當前總持倉價值</span>
              <div className="text-right">
                <span className="font-bold text-white">{fmtMoney(totalHoldingsUsd, ccy)}</span>
                <span className={`ml-1.5 text-[10px] ${colors.pnlText(totalUnrealizedPnlUsd)}`}>
                  {fmtSignedMoney(totalUnrealizedPnlUsd, ccy)}
                </span>
              </div>
            </div>
            <div className="flex items-center justify-between">
              <span className="text-[11px] text-[#848E9C]">已抽水可提領</span>
              <span className="font-semibold text-[#F96A24]">
                {fmtMoney(pools.skimmed_cash_pool_usd, ccy)}
              </span>
            </div>
          </div>
          <div className="mt-2.5 grid grid-cols-2 gap-1.5">
            <button
              type="button"
              onClick={onOpenWallet}
              className="rounded-md bg-[#1B1D22] py-1.5 text-[11px] font-medium text-[#EAECEF] transition hover:bg-[#2B2F36]"
            >
              {isSimAccount(brokerType) ? '調整模擬資金' : '調整餘額'}
            </button>
            <button
              type="button"
              onClick={onOpenWallet}
              className="rounded-md bg-[#1B1D22] py-1.5 text-[11px] font-medium text-[#EAECEF] transition hover:bg-[#2B2F36]"
            >
              三池與帳本
            </button>
          </div>
        </div>
      )}
    </div>
  )
}
