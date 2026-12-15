import { useEffect, useRef, useState } from 'react'
import {
  AlertTriangle,
  ChevronDown,
  ChevronUp,
  Grid3X3,
  Sparkles,
} from 'lucide-react'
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
  BrokerType,
  ClassicGridAiHorizon,
  ClassicGridAiResult,
  ClassicGridMode,
  ClassicGridPreviewResult,
  PoolAllocation,
} from '../types'
import { accountCurrency, fmtMoney, fmtPrice, isLiveAccount, isPaperAccount, isTwAccount } from '../utils/format'
import { resolveEffectiveFreeCash } from '../utils/cashDisplay'
import { accountShortLabel, orderCheckPlace } from '../utils/marketCopy'
import { useAppDialog } from './AppDialogProvider'
import type { ClassicGridChartOverlay } from './GridChart'

function parseSlippagePctStrict(raw: string): number | null {
  const trimmed = raw.trim()
  if (!trimmed) return 0.3
  const v = Number(trimmed)
  return Number.isFinite(v) && v >= 0 && v <= 10 ? v : null
}

function parseOptionalPriceStrict(raw: string): { valid: boolean; value: number | null } {
  const trimmed = raw.trim()
  if (!trimmed) return { valid: true, value: null }
  const v = Number(trimmed)
  if (!Number.isFinite(v) || v <= 0) return { valid: false, value: null }
  return { valid: true, value: v }
}

interface ClassicGridPanelProps {
  symbol: string
  currentPrice: number
  priceReady: boolean
  brokerType: BrokerType
  pools: PoolAllocation
  stagedBuyReservedUsd?: number
  effectiveFreeCashUsd?: number
  cashBlockActive?: boolean
  activeCompSig?: string
  openOrdersCount?: number
  killSwitch: boolean
  onOverlayChange?: (overlay: ClassicGridChartOverlay | null) => void
  onCompleted: () => Promise<void>
  onNotify: (msg: string) => void
}

function roundForMarket(px: number, isTw: boolean): number {
  if (!Number.isFinite(px) || px <= 0) return 0
  if (!isTw) return Number(px.toFixed(2))
  if (px < 10) return Math.round(px * 100) / 100
  if (px < 50) return Math.round(px * 20) / 20
  if (px < 100) return Math.round(px * 10) / 10
  if (px < 500) return Math.round(px * 2) / 2
  if (px < 1000) return Math.round(px)
  return Math.round(px / 5) * 5
}

function formatAiSourceLabel(src: string, fallbackUsed: boolean): string {
  if (fallbackUsed) return '保底模式'
  const lower = (src || '').toLowerCase()
  if (lower === 'yahoo') return 'Yahoo 日K'
  if (lower === 'cache') return '歷史快取'
  if (lower === 'simulated') return '模擬日K'
  if (lower === 'finmind') return 'FinMind 日K'
  if (lower === 'stooq') return 'Stooq 日K'
  if (lower === 'broker') return '券商日K'
  return '歷史日K'
}

const AI_HORIZONS: readonly { days: ClassicGridAiHorizon; label: string }[] = [
  { days: 30, label: '30日短波' },
  { days: 60, label: '60日標準' },
  { days: 120, label: '120日寬幅' },
]

export function ClassicGridPanel({
  symbol,
  currentPrice,
  priceReady,
  brokerType,
  pools,
  stagedBuyReservedUsd = 0,
  effectiveFreeCashUsd,
  cashBlockActive = false,
  activeCompSig = '',
  openOrdersCount = 0,
  killSwitch,
  onOverlayChange,
  onCompleted,
  onNotify,
}: ClassicGridPanelProps) {
  const dialog = useAppDialog()
  const isTw = isTwAccount(brokerType)
  const isPaper = isPaperAccount(brokerType)
  const ccy = accountCurrency(brokerType)
  const freeCash = resolveEffectiveFreeCash({
    brokerCashUsd: pools.broker_cash_usd || 0,
    stagedBuyReservedUsd,
    effectiveFreeCashUsd,
    cashBlockActive,
  })

  const [lowerStr, setLowerStr] = useState('')
  const [upperStr, setUpperStr] = useState('')
  const [gridCountStr, setGridCountStr] = useState('10')
  const [budgetStr, setBudgetStr] = useState(isTw ? '100000' : '2000')
  const [gridMode, setGridMode] = useState<ClassicGridMode>('arithmetic')
  const [previewOnChart, setPreviewOnChart] = useState(true)
  const [advOpen, setAdvOpen] = useState(false)
  const [triggerStr, setTriggerStr] = useState('')
  const [slippageStr, setSlippageStr] = useState('0.3')
  const [tpStr, setTpStr] = useState('')
  const [slStr, setSlStr] = useState('')
  const [initialBuyEnabled, setInitialBuyEnabled] = useState(true)
  const [trailingUpEnabled, setTrailingUpEnabled] = useState(false)
  const [trailingUpCapStr, setTrailingUpCapStr] = useState('')

  const [preview, setPreview] = useState<ClassicGridPreviewResult | null>(null)
  const [previewSig, setPreviewSig] = useState('')
  const [previewErr, setPreviewErr] = useState('')
  const [aiHorizon, setAiHorizon] = useState<ClassicGridAiHorizon>(60)
  const [aiRec, setAiRec] = useState<ClassicGridAiResult | null>(null)
  const [aiLoading, setAiLoading] = useState(false)
  const [aiErr, setAiErr] = useState('')
  const [submitting, setSubmitting] = useState(false)
  const inFlightRef = useRef(false)
  const mountedRef = useRef(true)
  const submitAbortRef = useRef<AbortController | null>(null)
  const userEditedRef = useRef(false)
  const prevScopeRef = useRef('')
  const seededScopeRef = useRef('')
  const aiSeqRef = useRef(0)

  useEffect(() => {
    mountedRef.current = true
    return () => {
      mountedRef.current = false
      submitAbortRef.current?.abort()
    }
  }, [])

  const applyFallbackRange = (basePx: number, horizon: ClassicGridAiHorizon) => {
    if (!Number.isFinite(basePx) || basePx <= 0) return
    const pct = horizon <= 30 ? 0.1 : horizon <= 60 ? 0.15 : 0.22
    const lo = roundForMarket(basePx * (1 - pct), isTw)
    const hi = roundForMarket(basePx * (1 + pct), isTw)
    setLowerStr(String(lo))
    setUpperStr(String(hi))
    setGridCountStr('10')
    setGridMode(pct > 0.125 ? 'geometric' : 'arithmetic')
  }

  const fetchAiParams = (
    targetHorizon: ClassicGridAiHorizon,
    basePx: number,
    explicitBudgetStr?: string,
    isAutoSeed = false
  ) => {
    if (!symbol || !Number.isFinite(basePx) || basePx <= 0) return
    if (!isAutoSeed) userEditedRef.current = false
    const seq = ++aiSeqRef.current
    const targetScope = `${brokerType}:${symbol}`
    const parsedBudget = Number(explicitBudgetStr ?? budgetStr)
    const effectiveBudget =
      Number.isFinite(parsedBudget) && parsedBudget > 0 ? parsedBudget : isTw ? 100000 : 2000
    const slip = parseSlippagePctStrict(slippageStr) ?? 0.3
    setAiLoading(true)
    setAiErr('')
    api
      .recommendClassicGrid(
        {
          symbol,
          horizon_days: targetHorizon,
          budget_usd: effectiveBudget,
          initial_buy_enabled: initialBuyEnabled,
          slippage_limit_pct: slip,
          current_price: isPaper && basePx > 0 ? basePx : undefined,
        },
        brokerType
      )
      .then((res) => {
        if (!mountedRef.current || aiSeqRef.current !== seq || prevScopeRef.current !== targetScope || res.symbol !== symbol) {
          return
        }
        // P2-6: if user already manually edited range/count while background auto-seed was in flight, preserve manual inputs!
        if (!(isAutoSeed && userEditedRef.current)) {
          setLowerStr(String(res.lower_price))
          setUpperStr(String(res.upper_price))
          setGridCountStr(String(res.grid_count))
          setGridMode(res.grid_mode)
        }
        setAiRec(res)
        setAiErr('')
      })
      .catch((err: unknown) => {
        if (!mountedRef.current || aiSeqRef.current !== seq || prevScopeRef.current !== targetScope) return
        if (!(isAutoSeed && userEditedRef.current)) {
          applyFallbackRange(basePx, targetHorizon)
        }
        setAiRec(null)
        setAiErr(err instanceof Error ? `量化試算暫時無法取得（${err.message}），已套用保底區間` : '量化試算暫時無法取得，已套用保底區間')
      })
      .finally(() => {
        if (mountedRef.current && aiSeqRef.current === seq) setAiLoading(false)
      })
  }

  // CR-P1-11 & P2-6: Unconditionally clear stale range/risk/trailing/preview/AI card on symbol or account switch,
  // then auto-seed quantitative AI parameters once fresh priceReady quote arrives.
  useEffect(() => {
    const scopeKey = `${brokerType}:${symbol}`
    const defaultBudget = isTw ? '100000' : '2000'
    const scopeChanged = scopeKey !== prevScopeRef.current
    if (scopeChanged) {
      prevScopeRef.current = scopeKey
      seededScopeRef.current = ''
      userEditedRef.current = false
      aiSeqRef.current += 1
      setLowerStr('')
      setUpperStr('')
      setTriggerStr('')
      setTpStr('')
      setSlStr('')
      setTrailingUpEnabled(false)
      setTrailingUpCapStr('')
      setInitialBuyEnabled(true)
      setBudgetStr(defaultBudget)
      setPreview(null)
      setPreviewSig('')
      setPreviewErr('')
      setAiRec(null)
      setAiErr('')
      setAiLoading(false)
      onOverlayChange?.(null)
    }
    if (symbol && seededScopeRef.current !== scopeKey && priceReady && currentPrice > 0) {
      seededScopeRef.current = scopeKey
      fetchAiParams(aiHorizon, currentPrice, scopeChanged ? defaultBudget : budgetStr, true)
    }
  }, [symbol, brokerType, priceReady, currentPrice, isTw, aiHorizon, onOverlayChange])

  const parsedSlip = parseSlippagePctStrict(slippageStr)
  const parsedTrigCheck = parseOptionalPriceStrict(triggerStr)
  const parsedTpCheck = parseOptionalPriceStrict(tpStr)
  const parsedSlCheck = parseOptionalPriceStrict(slStr)
  const parsedCapCheck = trailingUpEnabled ? parseOptionalPriceStrict(trailingUpCapStr) : { valid: true, value: null }
  const parsedTrailingCap = parsedCapCheck.value
  const parsedTpPreview = parsedTpCheck.value
  const inputValidationErr =
    parsedSlip === null
      ? '滑價控制必須介於 0% ~ 10%'
      : !parsedTrigCheck.valid
      ? '觸發價格格式無效（須大於 0 或留空）'
      : !parsedTpCheck.valid
      ? '自動止盈價格式無效（須大於 0 或留空）'
      : !parsedSlCheck.valid
      ? '自動止損價格式無效（須大於 0 或留空）'
      : !parsedCapCheck.valid
      ? '停止上移上限價格式無效（須大於 0 或留空）'
      : ''
  const currentPreviewSig = JSON.stringify([
    brokerType,
    symbol,
    lowerStr,
    upperStr,
    gridCountStr,
    budgetStr,
    gridMode,
    parsedSlip,
    initialBuyEnabled,
    trailingUpEnabled,
    trailingUpCapStr,
    tpStr,
  ])

  // Debounced server-side fixed-point preview
  useEffect(() => {
    const lo = Number(lowerStr)
    const hi = Number(upperStr)
    const n = Math.floor(Number(gridCountStr))
    const budget = Number(budgetStr)
    if (
      !symbol ||
      !priceReady ||
      !Number.isFinite(lo) ||
      !Number.isFinite(hi) ||
      lo <= 0 ||
      hi <= lo ||
      n < 2 ||
      n > 60 ||
      !Number.isFinite(budget) ||
      budget <= 0 ||
      parsedSlip === null
    ) {
      setPreview(null)
      setPreviewSig('')
      setPreviewErr('')
      onOverlayChange?.(null)
      return
    }
    const reqSig = currentPreviewSig
    let cancelled = false
    const ctrl = new AbortController()
    const timer = setTimeout(() => {
      api
        .previewClassicGrid(
          {
            symbol,
            lower_price: lo,
            upper_price: hi,
            grid_count: n,
            grid_mode: gridMode,
            budget_usd: budget,
            slippage_limit_pct: parsedSlip,
            initial_buy_enabled: initialBuyEnabled,
            trailing_up_enabled: trailingUpEnabled,
            trailing_up_cap_price: parsedTrailingCap,
            take_profit_price: parsedTpPreview,
            current_price: isPaper && currentPrice > 0 ? currentPrice : undefined,
          },
          brokerType,
          ctrl.signal
        )
        .then((res) => {
          if (cancelled || ctrl.signal.aborted) return
          setPreview(res)
          setPreviewSig(reqSig)
          setPreviewErr('')
        })
        .catch((err: unknown) => {
          if (cancelled || ctrl.signal.aborted) return
          setPreview(null)
          setPreviewSig('')
          setPreviewErr(err instanceof Error ? err.message : '試算失敗')
        })
    }, 240)
    return () => {
      cancelled = true
      clearTimeout(timer)
      ctrl.abort()
    }
  }, [
    symbol,
    priceReady,
    lowerStr,
    upperStr,
    gridCountStr,
    budgetStr,
    gridMode,
    parsedSlip,
    initialBuyEnabled,
    trailingUpEnabled,
    parsedTrailingCap,
    parsedTpPreview,
    currentPrice,
    isPaper,
    brokerType,
    pools.broker_cash_usd,
    stagedBuyReservedUsd,
    activeCompSig,
    openOrdersCount,
    currentPreviewSig,
    onOverlayChange,
  ])

  // Push preview lines onto K-line chart when ☑ 預覽網格 is enabled
  useEffect(() => {
    if (!onOverlayChange) return
    if (!previewOnChart || !preview || preview.grid_prices.length < 2) {
      onOverlayChange(null)
      return
    }
    const trig = Number(triggerStr)
    const tp = Number(tpStr)
    const sl = Number(slStr)
    onOverlayChange({
      gridPrices: preview.grid_prices,
      currentPrice: currentPrice || preview.reference_price,
      perGridShares: preview.per_grid_shares,
      initialBuyEnabled,
      isPreview: true,
      triggerPrice: Number.isFinite(trig) && trig > 0 ? trig : null,
      takeProfit: Number.isFinite(tp) && tp > 0 ? tp : null,
      stopLoss: Number.isFinite(sl) && sl > 0 ? sl : null,
    })
  }, [previewOnChart, preview, currentPrice, triggerStr, tpStr, slStr, onOverlayChange])

  useEffect(() => {
    return () => {
      onOverlayChange?.(null)
    }
  }, [onOverlayChange])

  const sliderPct = freeCash > 0 ? Math.min(100, Math.max(0, Math.round((Number(budgetStr || 0) / freeCash) * 100))) : 0

  const previewFresh = Boolean(preview && preview.symbol === symbol && previewSig === currentPreviewSig && !previewErr)
  const canSubmit =
    !submitting &&
    !killSwitch &&
    priceReady &&
    !inputValidationErr &&
    previewFresh &&
    preview != null &&
    preview.per_grid_shares > 0 &&
    preview.min_profit_pct > 0 &&
    preview.can_afford

  const handleSubmit = async () => {
    if (submitting || inFlightRef.current || killSwitch || !canSubmit) return
    inFlightRef.current = true
    setSubmitting(true)
    try {
      await _handleSubmitInner()
    } finally {
      inFlightRef.current = false
      if (mountedRef.current) setSubmitting(false)
    }
  }

  const _handleSubmitInner = async () => {
    const isStillValidContext = () => {
      if (!mountedRef.current || prevScopeRef.current !== `${brokerType}:${symbol}`) return false
      const sel = getSelectedAccountId()
      return !sel || sel === brokerType
    }
    const lo = Number(lowerStr)
    const hi = Number(upperStr)
    const n = Math.floor(Number(gridCountStr))
    const budget = Number(budgetStr)
    if (!Number.isFinite(lo) || !Number.isFinite(hi) || hi <= lo) {
      onNotify('請輸入有效的最低價與最高價區間')
      return
    }
    if (n < 2 || n > 60) {
      onNotify('網格數量必須介於 2 ~ 60 格之間')
      return
    }
    if (!Number.isFinite(budget) || budget <= 0) {
      onNotify('請輸入有效的總投資額')
      return
    }
    if (inputValidationErr || parsedSlip === null) {
      onNotify(inputValidationErr || '進階參數格式無效')
      return
    }
    const slip = parsedSlip
    const trig = parsedTrigCheck.value
    const tp = parsedTpCheck.value
    const sl = parsedSlCheck.value
    const cap = parsedCapCheck.value

    // CR-P1-10: Warn if this symbol already has an unresolved unknown order on this account.
    const unresolvedSameSym = getUnresolvedUnknownOrders().filter(
      (u) => u.accountId === brokerType && u.summary.includes(symbol)
    )
    if (unresolvedSameSym.length > 0) {
      const proceed = await dialog.confirm({
        title: '⚠️ 防重複建立警示',
        message: `標的 ${symbol} 目前尚有 ${unresolvedSameSym.length} 筆「結果不明」之委託／建單未核對：\n${unresolvedSameSym
          .map((u) => `• ${u.summary}`)
          .join('\n')}\n\n請先至${orderCheckPlace(brokerType)}確認是否已成立。若確定要送出（相同條件將沿用原防重複鍵），請按確認。`,
        confirmText: '確認仍要送出',
        tone: 'danger',
      })
      if (!proceed || !isStillValidContext()) return
    }

    // CR-P1-11 & P2-5: Mandatory fresh preview + abort/context guard + confirmation dialog on all non-paper accounts!
    if (!isPaper) {
      let fresh: ClassicGridPreviewResult
      submitAbortRef.current?.abort()
      const ctrl = new AbortController()
      submitAbortRef.current = ctrl
      try {
        fresh = await api.previewClassicGrid(
          {
            symbol,
            lower_price: lo,
            upper_price: hi,
            grid_count: n,
            grid_mode: gridMode,
            budget_usd: budget,
            slippage_limit_pct: slip,
            initial_buy_enabled: initialBuyEnabled,
            trailing_up_enabled: trailingUpEnabled,
            trailing_up_cap_price: cap,
            take_profit_price: tp,
          },
          brokerType,
          ctrl.signal
        )
      } catch (e) {
        if (!isStillValidContext() || ctrl.signal.aborted) return
        onNotify(`無法取得最新試算，尚未建立普通網格：${(e as Error).message}`)
        return
      }
      if (!isStillValidContext()) return
      if (fresh.per_grid_shares <= 0 || fresh.min_profit_pct <= 0 || !fresh.can_afford) {
        setPreview(fresh)
        onNotify(fresh.warnings[0] || '最新試算不符合建立條件，請調整參數')
        return
      }
      const modeLbl = isLiveAccount(brokerType)
        ? isTw
          ? '【🔴 永豐台股實盤 LIVE】'
          : '【🔴 永豐美股實盤 LIVE】'
        : `【${accountShortLabel(brokerType)}】`
      const initLine =
        initialBuyEnabled && fresh.initial_buy_shares > 0
          ? trig !== null
            ? `\n開單底倉：達觸發價（${fmtPrice(trig, ccy)}）啟動時預計買進約 ${fresh.initial_buy_shares.toLocaleString()} 股（約 ${fmtMoney(fresh.initial_buy_cost_usd, ccy)}）`
            : `\n開單底倉：立即買進約 ${fresh.initial_buy_shares.toLocaleString()} 股（約 ${fmtMoney(fresh.initial_buy_cost_usd, ccy)}）`
          : '\n開單模式：純低接不預買'
      const ok = await dialog.confirm({
        title: `${modeLbl} 確認建立普通網格`,
        message: `標的：${symbol}\n區間：${fmtPrice(lo, ccy)} ~ ${fmtPrice(hi, ccy)}（${n} 格 · ${
          gridMode === 'geometric' ? '等比' : '等差'
        }）\n每格掛單：${fresh.per_grid_shares.toLocaleString()} 股 · 總需資金 ${fmtMoney(
          fresh.required_budget_usd,
          ccy
        )}${trig !== null ? `\n啟動觸發價：${fmtPrice(trig, ccy)}` : ''}${initLine}${
          tp ? `\n自動止盈：${fmtPrice(tp, ccy)}` : ''
        }${sl ? `\n自動止損：${fmtPrice(sl, ccy)}` : ''}${
          trailingUpEnabled
            ? `\n移動網格：開啟${cap ? `（停止上移上限 ${fmtPrice(cap, ccy)}）` : '（不設上移上限）'}`
            : ''
        }\n\n建立後將於可交易時段自動掛單執行，確定建立？`,
        confirmText: '確認建立普通網格',
        tone: isLiveAccount(brokerType) ? 'danger' : 'warning',
      })
      if (!ok || !isStillValidContext()) return
    }
    if (!isStillValidContext()) return

    const sig = JSON.stringify([
      'classic_grid',
      brokerType,
      symbol,
      lo,
      hi,
      n,
      gridMode,
      budget,
      slip,
      initialBuyEnabled,
      trailingUpEnabled,
      cap,
      trig,
      tp,
      sl,
    ])
    const summary = `建立 ${symbol} 普通網格（${fmtMoney(budget, ccy)} · ${n} 格）`
    const idemKey = getOrCreatePendingOrderKey('bot', brokerType, sig, 'bot', summary)
    try {
      const res = await api.createClassicGridBot(
        {
          symbol,
          lower_price: lo,
          upper_price: hi,
          grid_count: n,
          grid_mode: gridMode,
          budget_usd: budget,
          slippage_limit_pct: slip,
          initial_buy_enabled: initialBuyEnabled,
          trailing_up_enabled: trailingUpEnabled,
          trailing_up_cap_price: cap,
          trigger_price: trig,
          take_profit_price: tp,
          stop_loss_price: sl,
          current_price: isPaper && currentPrice > 0 ? currentPrice : undefined,
        },
        idemKey,
        brokerType
      )
      if (res.unknown || res.initial_order_unknown) {
        // P1-4: Retain idempotency key & surface persistent unknown-order banner when initial buy timed out!
        markPendingOrderUnknown(
          'bot',
          brokerType,
          sig,
          summary,
          res.message || '普通網格開單底倉／掛單送出結果不明（券商回應逾時）',
          idemKey
        )
        onNotify(res.message || `⚠️ 普通網格已建立，但開單底倉送出結果不明，請先核對${orderCheckPlace(brokerType)}，切勿重複建立`)
      } else {
        clearPendingOrderKey('bot', brokerType, sig)
        onNotify(`已建立普通網格機器人：${res.bot.name}（${n} 格 · ${gridMode === 'geometric' ? '等比' : '等差'}）`)
      }
      onOverlayChange?.(null)
      await onCompleted()
    } catch (err: unknown) {
      const msg = err instanceof Error ? err.message : '建立普通網格失敗'
      if (isDefiniteRejectionError(err)) {
        clearPendingOrderKey('bot', brokerType, sig)
        onNotify(`建立普通網格失敗：${msg}`)
      } else {
        markPendingOrderUnknown('bot', brokerType, sig, summary, msg, idemKey)
        onNotify(
          isAmbiguousOrderError(err)
            ? `⚠️ ${msg}`
            : `⚠️ 普通網格建單結果不明（${msg}），請先檢查機器人列表與${orderCheckPlace(brokerType)}，切勿重複建立`
        )
      }
    }
  }

  return (
    <div className="space-y-3 pb-20 text-xs lg:pb-3" data-testid="classic-grid-panel">
      {/* Header + Quantitative AI Auto Fill */}
      <div className="space-y-1.5">
        <div className="flex items-center justify-between">
          <div className="flex items-center gap-1.5 font-semibold text-white">
            <Grid3X3 className="h-3.5 w-3.5 text-[#F96A24]" />
            <span>普通網格（低買高賣區間套利）</span>
          </div>
          <button
            type="button"
            data-testid="cg-ai-btn"
            onClick={() => fetchAiParams(aiHorizon, currentPrice)}
            disabled={aiLoading || !priceReady || currentPrice <= 0}
            className="inline-flex items-center gap-1 rounded px-1.5 py-0.5 text-[11px] font-medium text-[#F96A24] hover:bg-[#F96A24]/15 disabled:opacity-40"
          >
            <Sparkles className="h-3 w-3" /> {aiLoading ? '量化計算中...' : '智能參數'}
          </button>
        </div>

        {/* Lookback Horizon Pills (30d / 60d / 120d) */}
        <div className="grid grid-cols-3 gap-1 rounded border border-[#22252C] bg-[#0B0C0E] p-0.5">
          {AI_HORIZONS.map(({ days, label }) => (
            <button
              key={days}
              type="button"
              data-testid={`cg-ai-horizon-${days}`}
              disabled={aiLoading || !priceReady || currentPrice <= 0}
              onClick={() => {
                setAiHorizon(days)
                fetchAiParams(days, currentPrice)
              }}
              className={`rounded py-1 text-[10px] font-semibold transition disabled:opacity-50 ${
                aiHorizon === days
                  ? 'bg-[#F96A24] text-black'
                  : 'text-[#848E9C] hover:bg-[#191C22] hover:text-white'
              }`}
            >
              {label}
            </button>
          ))}
        </div>

        {/* Quantitative Historical Backtest Summary Card */}
        {aiRec && aiRec.symbol === symbol && (
          <div
            data-testid="cg-ai-card"
            className="space-y-1.5 rounded border border-[#262A34] bg-[#0D1015] px-2.5 py-2 text-[10px]"
          >
            <div className="flex items-center justify-between gap-1">
              <span className="font-semibold text-[#EAECEF]">
                量化建議（{aiRec.horizon_days}日 · {aiRec.grid_mode === 'geometric' ? '等比' : '等差'} · 寬度{' '}
                {aiRec.range_width_pct.toFixed(1)}%）
              </span>
              <span
                className={`rounded px-1.5 py-0.5 font-mono-num text-[9px] font-semibold ${
                  aiRec.fallback_used
                    ? 'bg-amber-500/20 text-amber-300'
                    : 'bg-sky-500/15 text-sky-300'
                }`}
              >
                {formatAiSourceLabel(aiRec.data_source, aiRec.fallback_used)}
              </span>
            </div>

            {aiRec.fallback_used ? (
              <div className="text-amber-200/90">{aiRec.rationale}</div>
            ) : (
              <div className="grid grid-cols-2 gap-x-2 gap-y-1 font-mono-num text-[10px]">
                <div className="flex justify-between">
                  <span className="text-[#848E9C]">ATR(14)</span>
                  <span className="text-[#EAECEF]">
                    {fmtPrice(aiRec.atr_14, ccy)} ({aiRec.atr_14_pct.toFixed(2)}%)
                  </span>
                </div>
                <div className="flex justify-between">
                  <span className="text-[#848E9C]">區間覆蓋</span>
                  <span className="text-[#EAECEF]">
                    {aiRec.in_range_days_pct.toFixed(0)}% ({aiRec.bars_used}日)
                  </span>
                </div>
                <div className="flex justify-between">
                  <span className="text-[#848E9C]">參考套利</span>
                  <span className="text-emerald-400">
                    {aiRec.backtest_arbitrage_count}次 / {fmtMoney(aiRec.backtest_grid_profit_usd, ccy)}
                  </span>
                </div>
                <div className="flex justify-between">
                  <span className="text-[#848E9C]">參考年化/回撤</span>
                  <span className="text-[#EAECEF]">
                    <span className="text-emerald-400">{aiRec.backtest_grid_apr_pct.toFixed(1)}%</span>
                    {' / '}
                    <span className="text-rose-300">-{aiRec.max_drawdown_pct.toFixed(1)}%</span>
                  </span>
                </div>
              </div>
            )}

            {/* Non-intrusive 1-click risk suggestion pills (never auto-overwrite manual SL / trailing) */}
            {(aiRec.suggested_stop_loss_price != null || aiRec.suggested_trailing_up_cap_price != null) && (
              <div className="flex flex-wrap gap-1.5 border-t border-[#1C2029] pt-1.5">
                {aiRec.suggested_stop_loss_price != null && (
                  <button
                    type="button"
                    data-testid="cg-apply-ai-sl"
                    onClick={() => {
                      setSlStr(String(aiRec.suggested_stop_loss_price))
                      setAdvOpen(true)
                      onNotify(`已套用建議止損價 ${fmtPrice(aiRec.suggested_stop_loss_price!, ccy)}`)
                    }}
                    className="rounded border border-rose-500/35 bg-rose-500/10 px-1.5 py-0.5 text-[10px] text-rose-200 hover:bg-rose-500/20"
                  >
                    套用建議止損 {fmtPrice(aiRec.suggested_stop_loss_price, ccy)}
                  </button>
                )}
                {aiRec.suggested_trailing_up_cap_price != null && (
                  <button
                    type="button"
                    data-testid="cg-apply-ai-cap"
                    onClick={() => {
                      setTrailingUpEnabled(true)
                      setTrailingUpCapStr(String(aiRec.suggested_trailing_up_cap_price))
                      setAdvOpen(true)
                      onNotify(
                        `已開啟移動網格並套用建議上移上限 ${fmtPrice(aiRec.suggested_trailing_up_cap_price!, ccy)}`
                      )
                    }}
                    className="rounded border border-amber-500/35 bg-amber-500/10 px-1.5 py-0.5 text-[10px] text-amber-200 hover:bg-amber-500/20"
                  >
                    套用建議上移上限 {fmtPrice(aiRec.suggested_trailing_up_cap_price, ccy)}
                  </button>
                )}
              </div>
            )}

            <div className="text-[9px] text-[#6E7785]">※ {aiRec.disclaimer}</div>
          </div>
        )}

        {aiErr && (
          <div className="rounded border border-amber-500/30 bg-amber-950/25 px-2 py-1 text-[10px] text-amber-200">
            {aiErr}
          </div>
        )}
      </div>

      {/* Lower / Upper Price Range */}
      <div className="grid grid-cols-2 gap-2">
        <label className="rounded border border-[#2A2E39] bg-[#0B0C0E] px-2.5 py-1.5 focus-within:border-[#F96A24]">
          <span className="block text-[10px] text-[#848E9C]">最低價 ({ccy})</span>
          <input
            type="number"
            step="any"
            value={lowerStr}
            onChange={(e) => {
              userEditedRef.current = true
              setLowerStr(e.target.value)
            }}
            placeholder="區間下限"
            data-testid="cg-lower-input"
            className="mt-0.5 w-full bg-transparent font-mono-num text-xs text-white outline-none"
          />
        </label>
        <label className="rounded border border-[#2A2E39] bg-[#0B0C0E] px-2.5 py-1.5 focus-within:border-[#F96A24]">
          <span className="block text-[10px] text-[#848E9C]">最高價 ({ccy})</span>
          <input
            type="number"
            step="any"
            value={upperStr}
            onChange={(e) => {
              userEditedRef.current = true
              setUpperStr(e.target.value)
            }}
            placeholder="區間上限"
            data-testid="cg-upper-input"
            className="mt-0.5 w-full bg-transparent font-mono-num text-xs text-white outline-none"
          />
        </label>
      </div>

      {/* Grid Count + Fee-Adjusted Per-Grid Profit Rate */}
      <div className="rounded border border-[#2A2E39] bg-[#0B0C0E] px-2.5 py-2">
        <div className="flex items-center justify-between">
          <span className="text-[11px] text-[#848E9C]">網格數量</span>
          <div className="flex items-center gap-1.5">
            <input
              type="number"
              min={2}
              max={60}
              value={gridCountStr}
              onChange={(e) => {
                userEditedRef.current = true
                setGridCountStr(e.target.value)
              }}
              data-testid="cg-count-input"
              className="w-16 rounded border border-[#2A2E39] bg-[#14161B] px-2 py-0.5 text-right font-mono-num text-xs text-white outline-none focus:border-[#F96A24]"
            />
            <span className="text-[10px] text-[#5E6673]">2-60</span>
          </div>
        </div>
        <div className="mt-1.5 flex items-center justify-between border-t border-[#1D2027] pt-1.5 text-[11px]">
          <span className="text-[#848E9C]">每格利潤率（已扣手續費）</span>
          <span className="font-mono-num font-semibold text-emerald-400">
            {preview
              ? `${preview.min_profit_pct.toFixed(2)}% ~ ${preview.max_profit_pct.toFixed(2)}%`
              : '--'}
          </span>
        </div>
      </div>

      {/* Preview Grid Checkbox */}
      <div className="flex items-center justify-end">
        <label className="inline-flex cursor-pointer items-center gap-1.5 text-[11px] text-[#EAECEF]">
          <input
            type="checkbox"
            checked={previewOnChart}
            onChange={(e) => setPreviewOnChart(e.target.checked)}
            className="h-3.5 w-3.5 accent-[#F96A24]"
          />
          <span>預覽網格</span>
        </label>
      </div>

      {/* Total Investment + Percentage Slider */}
      <div className="space-y-1.5">
        <div className="flex items-center justify-between rounded border border-[#2A2E39] bg-[#0B0C0E] px-2.5 py-2 focus-within:border-[#F96A24]">
          <span className="text-[11px] text-[#848E9C]">總投資額</span>
          <div className="flex items-center gap-1.5">
            <input
              type="number"
              step="any"
              value={budgetStr}
              onChange={(e) => setBudgetStr(e.target.value)}
              data-testid="cg-budget-input"
              className="w-28 bg-transparent text-right font-mono-num text-xs font-semibold text-white outline-none"
            />
            <span className="text-[11px] font-semibold text-[#EAECEF]">{ccy}</span>
          </div>
        </div>
        <input
          type="range"
          min={0}
          max={100}
          value={sliderPct}
          onChange={(e) => {
            const p = Number(e.target.value)
            if (freeCash > 0) setBudgetStr(String(Math.floor((freeCash * p) / 100)))
          }}
          className="h-1.5 w-full cursor-pointer accent-[#F96A24]"
        />
        <div className="grid grid-cols-5 gap-1 text-center font-mono-num text-[10px]">
          {[0, 25, 50, 75, 100].map((pct) => (
            <button
              key={pct}
              type="button"
              onClick={() => {
                if (freeCash > 0) setBudgetStr(String(Math.floor((freeCash * pct) / 100)))
              }}
              className="rounded bg-[#16181D] py-0.5 text-[#848E9C] hover:bg-[#22252C] hover:text-white"
            >
              {pct}%
            </button>
          ))}
        </div>
      </div>

      {/* Live Preview Stats */}
      <div className="space-y-1 rounded border border-[#1E2128] bg-[#0E1013] px-2.5 py-2 font-mono-num text-[11px]">
        <div className="flex justify-between">
          <span className="text-[#848E9C]">實際可下單自由資金</span>
          <span className="text-[#EAECEF]">
            {cashBlockActive ? `${fmtMoney(0, ccy)}（待餘額驗證或對齊）` : fmtMoney(freeCash, ccy)}
          </span>
        </div>
        <div className="flex justify-between">
          <span className="text-[#848E9C]">每格套利額</span>
          <span className="text-[#EAECEF]">
            {preview ? fmtMoney(preview.per_grid_notional_usd, ccy) : '--'}
          </span>
        </div>
        <div className="flex justify-between">
          <span className="text-[#848E9C]">每格掛單量</span>
          <span className="text-[#EAECEF]">
            {preview && preview.per_grid_shares > 0
              ? `${preview.per_grid_shares} 股（買 ${preview.buy_grid_count} 格 / 賣 ${preview.sell_grid_count} 格）`
              : '--'}
          </span>
        </div>
        {preview && preview.initial_buy_shares > 0 && (
          <div className="flex justify-between">
            <span className="text-[#848E9C]">開單底倉預買</span>
            <span className="text-sky-300">
              {preview.initial_buy_shares} 股（約 {fmtMoney(preview.initial_buy_cost_usd, ccy)}）
            </span>
          </div>
        )}
      </div>

      {/* Warnings / Errors */}
      {(inputValidationErr || previewErr || (preview && preview.warnings.length > 0)) && (
        <div className="space-y-1 rounded border border-amber-500/35 bg-amber-950/30 px-2.5 py-1.5 text-[11px] text-amber-200">
          {inputValidationErr && (
            <div className="flex items-start gap-1.5">
              <AlertTriangle className="mt-0.5 h-3.5 w-3.5 shrink-0 text-amber-400" />
              <span>{inputValidationErr}</span>
            </div>
          )}
          {previewErr && (
            <div className="flex items-start gap-1.5">
              <AlertTriangle className="mt-0.5 h-3.5 w-3.5 shrink-0 text-amber-400" />
              <span>{previewErr}</span>
            </div>
          )}
          {preview?.warnings.map((w, i) => (
            <div key={i} className="flex items-start gap-1.5">
              <AlertTriangle className="mt-0.5 h-3.5 w-3.5 shrink-0 text-amber-400" />
              <span>{w}</span>
            </div>
          ))}
        </div>
      )}

      {/* Expandable Advanced Section (Pionex Screenshot Match) */}
      <div className="rounded border border-[#22252C] bg-[#0E1013]">
        <button
          type="button"
          onClick={() => setAdvOpen((v) => !v)}
          className="flex w-full items-center justify-between px-2.5 py-2 text-[11px] font-semibold text-[#EAECEF]"
        >
          <span>進階設定（觸發價 / 止盈止損 / 等差等比 / 移動網格）</span>
          {advOpen ? <ChevronUp className="h-3.5 w-3.5 text-[#848E9C]" /> : <ChevronDown className="h-3.5 w-3.5 text-[#848E9C]" />}
        </button>

        {advOpen && (
          <div className="space-y-2 border-t border-[#22252C] px-2.5 py-2.5 text-[11px]">
            <div className="flex items-center justify-between gap-2">
              <span className="text-[#848E9C]">觸發價格（選填）</span>
              <input
                type="number"
                step="any"
                value={triggerStr}
                onChange={(e) => setTriggerStr(e.target.value)}
                placeholder="不設則立即開單"
                className="w-32 rounded border border-[#2A2E39] bg-[#0B0C0E] px-2 py-1 text-right font-mono-num text-white outline-none focus:border-[#F96A24]"
              />
            </div>
            <div className="flex items-center justify-between gap-2">
              <span className="text-[#848E9C]">滑價控制 (%)</span>
              <input
                type="number"
                step="0.05"
                value={slippageStr}
                onChange={(e) => setSlippageStr(e.target.value)}
                className="w-24 rounded border border-[#2A2E39] bg-[#0B0C0E] px-2 py-1 text-right font-mono-num text-white outline-none focus:border-[#F96A24]"
              />
            </div>
            <div className="flex items-center justify-between gap-2">
              <span className="text-[#848E9C]">自動止盈（&gt;上限）</span>
              <input
                type="number"
                step="any"
                value={tpStr}
                onChange={(e) => setTpStr(e.target.value)}
                placeholder="未設定"
                className="w-32 rounded border border-[#2A2E39] bg-[#0B0C0E] px-2 py-1 text-right font-mono-num text-white outline-none focus:border-[#F96A24]"
              />
            </div>
            <div className="flex items-center justify-between gap-2">
              <span className="text-[#848E9C]">自動止損（&lt;下限）</span>
              <input
                type="number"
                step="any"
                data-testid="cg-sl-input"
                value={slStr}
                onChange={(e) => setSlStr(e.target.value)}
                placeholder="未設定"
                className="w-32 rounded border border-[#2A2E39] bg-[#0B0C0E] px-2 py-1 text-right font-mono-num text-white outline-none focus:border-[#F96A24]"
              />
            </div>

            {/* Grid Mode Toggle */}
            <div className="flex items-center justify-between gap-2">
              <span className="text-[#848E9C]">網格掛單模式</span>
              <div className="grid grid-cols-2 gap-1 rounded bg-[#16181D] p-0.5">
                {(
                  [
                    ['geometric', '等比間隔'],
                    ['arithmetic', '等差間隔'],
                  ] as const
                ).map(([m, lbl]) => (
                  <button
                    key={m}
                    type="button"
                    onClick={() => {
                      userEditedRef.current = true
                      setGridMode(m)
                    }}
                    className={`rounded px-2 py-0.5 text-[10px] font-semibold transition ${
                      gridMode === m ? 'bg-[#F96A24] text-black' : 'text-[#848E9C] hover:text-white'
                    }`}
                  >
                    {lbl}
                  </button>
                ))}
              </div>
            </div>

            {/* Initial Buy Mode */}
            <div className="flex items-center justify-between gap-2">
              <span className="text-[#848E9C]">開單投資模式</span>
              <div className="grid grid-cols-2 gap-1 rounded bg-[#16181D] p-0.5">
                <button
                  type="button"
                  onClick={() => setInitialBuyEnabled(true)}
                  className={`rounded px-2 py-0.5 text-[10px] font-semibold transition ${
                    initialBuyEnabled ? 'bg-[#F96A24] text-black' : 'text-[#848E9C] hover:text-white'
                  }`}
                >
                  開單即買入
                </button>
                <button
                  type="button"
                  onClick={() => setInitialBuyEnabled(false)}
                  className={`rounded px-2 py-0.5 text-[10px] font-semibold transition ${
                    !initialBuyEnabled ? 'bg-[#F96A24] text-black' : 'text-[#848E9C] hover:text-white'
                  }`}
                >
                  純低接不預買
                </button>
              </div>
            </div>

            {/* Trailing Up (Pionex-style 1A/2A + optional cap) */}
            <div className="space-y-1.5 rounded border border-[#232730] bg-[#121419] p-2">
              <label className="flex cursor-pointer items-center justify-between">
                <span className="text-[#EAECEF]">移動網格（向上跟漲）</span>
                <input
                  type="checkbox"
                  data-testid="cg-trailing-toggle"
                  checked={trailingUpEnabled}
                  onChange={(e) => {
                    setTrailingUpEnabled(e.target.checked)
                    if (!e.target.checked) setTrailingUpCapStr('')
                  }}
                  className="h-3.5 w-3.5 accent-[#F96A24]"
                />
              </label>
              {trailingUpEnabled && (
                <div className="space-y-1.5 border-t border-[#1E222B] pt-1.5">
                  <div className="flex items-center justify-between gap-2">
                    <span className="text-[10px] text-[#848E9C]">停止上移上限（選填，&gt;上限）</span>
                    <input
                      type="number"
                      step="any"
                      data-testid="cg-trailing-cap-input"
                      value={trailingUpCapStr}
                      onChange={(e) => setTrailingUpCapStr(e.target.value)}
                      placeholder="不限制"
                      className="w-28 rounded border border-[#2A2E39] bg-[#0B0C0E] px-2 py-0.5 text-right font-mono-num text-[11px] text-white outline-none focus:border-[#F96A24]"
                    />
                  </div>
                  <div className="text-[10px] leading-relaxed text-[#7F8896]">
                    漲破「上限+1格」且空手時自動撤舊買單並上移 1 格；總預算內自動微調每格股數（最低 1 股），不市價追高、止損維持固定。
                  </div>
                </div>
              )}
            </div>
          </div>
        )}
      </div>

      {/* Submit CTA */}
      <button
        type="button"
        disabled={!canSubmit}
        onClick={handleSubmit}
        data-testid="cg-submit-btn"
        className="w-full rounded-lg bg-[#F96A24] py-2.5 text-xs font-bold text-white shadow-lg shadow-[#F96A24]/20 transition hover:bg-[#FF7A38] disabled:cursor-not-allowed disabled:opacity-45"
      >
        {killSwitch
          ? '急停開啟中，禁止建立機器人'
          : !priceReady
          ? '等待即時報價就緒...'
          : submitting
          ? '建立中...'
          : `創建 ${symbol} 普通網格機器人`}
      </button>
    </div>
  )
}
