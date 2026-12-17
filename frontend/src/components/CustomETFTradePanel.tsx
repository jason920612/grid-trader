import { useEffect, useMemo, useRef, useState } from 'react'
import {
  AlertTriangle,
  ArrowDownLeft,
  ArrowUpRight,
  CheckCircle2,
  Clock,
  Edit3,
  Landmark,
  RefreshCw,
  Scale,
  Trash2,
  X,
} from 'lucide-react'
import { useAppDialog } from './AppDialogProvider'
import { api, UNKNOWN_ORDER_EVENT } from '../api'
import type {
  CustomETFItem,
  CustomETFTradePreview,
  DashboardSnapshot,
  TifType,
} from '../types'
import {
  accountCurrency,
  fmtAltMoney,
  fmtMoney,
  fmtPrice,
  fmtSignedMoney,
  getMarketColors,
  isLiveAccount,
  isPaperAccount,
  isTwAccount,
} from '../utils/format'
import { brokerCashForReview, resolveEffectiveFreeCash } from '../utils/cashDisplay'
import { receiptAfterEtfCancel, type EtfPanelReceipt } from '../utils/etfReceipt'
import { etfQueuePlan, etfTifOptions, twEtfQueueHint } from '../utils/etfTif'
import { etfQuoteBlock, etfTradeControls } from '../utils/etfTradeControls'
import { useTradeContext } from '../utils/useTradeContext'
import { etfActionLabel, submitEtfOrder } from '../utils/etfSubmission'
import type { DashboardRefresh } from '../utils/reconcileStatus'
import { orderNotice } from '../utils/orderNotice'
import { hasUnresolvedUnknownKey } from '../utils/orderSubmissionGuard'
import { isCustomEtfListFresh, isCustomEtfRequestable, useCustomEtfRequestable } from '../utils/liveCustomEtfs'
import { CashDeficitAckModal } from './CashDeficitAckModal'
import type { ColorScheme } from '../types'

interface CustomETFTradePanelProps {
  etf: CustomETFItem
  dashboard: DashboardSnapshot
  colorScheme: ColorScheme
  variant?: 'terminal' | 'card'
  initialAction?: 'BUY' | 'SELL' | 'REBALANCE'
  initialActionSeq?: number
  onActionPrefillApplied?: () => void
  showMainAccountFooter?: boolean
  onRefresh: DashboardRefresh
  onOpenWallet?: () => void
  onOpenCashDeficitAck?: () => void
  onManageEtf?: (etfId: string) => void
  onDeleteEtf?: (etfId: string) => Promise<boolean>
  deletingEtf?: boolean
  onNotify: (msg: string) => void
}

export function CustomETFTradePanel({
  etf,
  dashboard,
  colorScheme,
  variant = 'terminal',
  initialAction,
  initialActionSeq,
  onActionPrefillApplied,
  showMainAccountFooter = false,
  onRefresh,
  onOpenWallet,
  onOpenCashDeficitAck,
  onManageEtf,
  onDeleteEtf,
  deletingEtf = false,
  onNotify,
}: CustomETFTradePanelProps) {
  const dialog = useAppDialog()
  const colors = getMarketColors(colorScheme)
  const acctId = dashboard.account?.account_id || dashboard.broker.broker_type
  const acctLabel = dashboard.account?.label || dashboard.broker.mode_label || acctId
  const isPaper = isPaperAccount(acctId)
  const isTw = isTwAccount(acctId)
  const isLive = isLiveAccount(acctId)
  const ccy = dashboard.account?.currency || accountCurrency(acctId)
  const fxRate = dashboard.summary.usd_twd_rate || 32.5
  const killSwitch = dashboard.settings.kill_switch
  const freeCash = resolveEffectiveFreeCash({
    brokerCashUsd: dashboard.summary.available_broker_cash_usd,
    stagedBuyReservedUsd: dashboard.summary.staged_buy_reserved_usd ?? 0,
    effectiveFreeCashUsd:
      dashboard.anti_default_guard?.effective_free_cash_usd ??
      dashboard.summary.free_unencumbered_cash_usd,
    cashBlockActive: Boolean(dashboard.anti_default_guard?.cash_block_active),
  })
  const marketSession = dashboard.market_session
  const isOffHours = marketSession ? !marketSession.can_execute_rth_now : false
  const forceQueueOffHours =
    isOffHours && (!isPaper || Boolean(dashboard.settings.enforce_rth_in_paper))
  const maxBuyGapChasePct = dashboard.settings.max_buy_gap_chase_pct ?? 2.0
  const maxSellGapDropPct = dashboard.settings.max_sell_gap_drop_pct ?? 2.0

  const [tradeAction, setTradeAction] = useState<'BUY' | 'SELL' | 'REBALANCE'>(
    initialAction || 'BUY'
  )
  const [budgetUsd, setBudgetUsd] = useState<string>(isTw ? '100000' : '5000')
  const [sellRatioPct, setSellRatioPct] = useState<string>('100')
  const [tif, setTif] = useState<TifType>(isTw ? 'ROD' : 'DAY')
  const [slippagePct, setSlippagePct] = useState<string>(String(etf.slippage_limit_pct ?? 0.5))
  const [tradeNote, setTradeNote] = useState<string>('')
  const [queueForOpen, setQueueForOpen] = useState<boolean>(false)
  const [preview, setPreview] = useState<CustomETFTradePreview | null>(null)
  const [previewSig, setPreviewSig] = useState<string>('')
  const [previewErr, setPreviewErr] = useState<string>('')
  const [previewLoading, setPreviewLoading] = useState<boolean>(false)
  const [tradeSubmitting, setTradeSubmitting] = useState<boolean>(false)
  const [lastReceipt, setLastReceipt] = useState<EtfPanelReceipt | null>(null)
  const [cancellingCompId, setCancellingCompId] = useState<string | null>(null)
  const [cancellingAllComps, setCancellingAllComps] = useState<boolean>(false)
  const [localDeficitAckOpen, setLocalDeficitAckOpen] = useState<boolean>(false)

  useEffect(() => {
    setLocalDeficitAckOpen(false)
  }, [acctId])

  const requestedQueue = forceQueueOffHours || (isOffHours && queueForOpen)
  const planSig = JSON.stringify([
    acctId, etf.id, tradeAction, tradeAction === 'BUY' ? budgetUsd : '',
    tradeAction === 'SELL' ? sellRatioPct : '', slippagePct, requestedQueue,
    marketSession?.is_rth, marketSession?.can_execute_rth_now, marketSession?.is_preopen_auction, marketSession?.is_closing_auction,
  ])
  const currentPlan = preview && preview.etf_id === etf.id && previewSig === planSig ? preview : null
  const tifPlan = previewLoading || previewErr ? null : currentPlan
  const tifOptions = etfTifOptions(isTw, marketSession, tifPlan, requestedQueue, tif)
  const effTif = tifOptions.includes(tif) ? tif : tifOptions[0]
  const preopen = isTw && marketSession?.is_preopen_auction
  const { willQueueForOpen, immediate, opening } = etfQueuePlan(
    effTif, requestedQueue, preopen, currentPlan, marketSession?.next_rth_exec_tw)
  const queueAction = immediate ? `開盤後送出整股 ${effTif} 限價單`
    : isTw ? '起掛 ROD 限價單' : '開盤緩衝後送出限價單'

  const etfRequestable = useCustomEtfRequestable(acctId, etf.id)
  const previewSeqRef = useRef(0)
  const tradeInFlightRef = useRef(false)
  const tradeIdemRef = useRef<{ sig: string; key: string } | null>(null)
  const prevEtfKeyRef = useRef<string>(`${acctId}:${etf.id}`)
  const prevIsTwRef = useRef<boolean>(isTw)
  const appliedActionSeqRef = useRef<number>(0)

  // Once the background poll settles this ticket, retire its stale warning
  // without hiding the receipt of a newer trade in the same panel.
  useEffect(() => {
    const key = lastReceipt?.pendingKey
    if (!key) return
    const syncReceipt = () => {
      if (!hasUnresolvedUnknownKey(key)) {
        setLastReceipt(current => current?.pendingKey === key ? null : current)
      }
    }
    window.addEventListener(UNKNOWN_ORDER_EVENT, syncReceipt)
    syncReceipt()
    return () => window.removeEventListener(UNKNOWN_ORDER_EVENT, syncReceipt)
  }, [lastReceipt?.pendingKey])

  // Keep TIF & default budget aligned when switching US <-> TW accounts
  useEffect(() => {
    if (prevIsTwRef.current !== isTw) {
      prevIsTwRef.current = isTw
      setTif(isTw ? 'ROD' : 'DAY')
      setBudgetUsd(isTw ? '100000' : '5000')
    } else if (tifPlan && tif !== effTif) {
      setTif(effTif)
    }
  }, [isTw, tif, effTif, tifPlan])

  // P11 P3-4: Reset form fields, stale preview & receipt cleanly when switching selected ETF or account!
  useEffect(() => {
    const key = `${acctId}:${etf.id}`
    if (prevEtfKeyRef.current !== key) {
      prevEtfKeyRef.current = key
      setSlippagePct(String(etf.slippage_limit_pct ?? 0.5))
      setTradeNote('')
      setSellRatioPct('100')
      setQueueForOpen(false)
      if (!initialActionSeq || initialActionSeq === appliedActionSeqRef.current) {
        setTradeAction('BUY')
      }
      setPreview(null)
      setPreviewSig('')
      setPreviewErr('')
      setPreviewLoading(false)
      setLastReceipt(null)
    }
  }, [acctId, etf.id, etf.slippage_limit_pct, initialActionSeq])

  // P11 P2-2: Apply explicit one-shot action prefill (e.g. clicking "賣出" from positions dock) and consume it in parent!
  useEffect(() => {
    if (
      initialAction &&
      initialActionSeq &&
      initialActionSeq !== appliedActionSeqRef.current
    ) {
      appliedActionSeqRef.current = initialActionSeq
      setTradeAction(initialAction)
      onActionPrefillApplied?.()
    }
  }, [initialAction, initialActionSeq, onActionPrefillApplied])

  const etfComps = useMemo(
    () =>
      (dashboard.compensation_queue ?? []).filter(
        (c) =>
          c.source === 'custom_etf' &&
          (c.custom_etf_id ?? c.bot_id) === etf.id &&
          (c.status === 'queued' || c.status === 'processing' || c.status === 'resting_limit')
      ),
    [dashboard.compensation_queue, etf.id]
  )
  const allActiveCompSig = useMemo(
    () =>
      (dashboard.compensation_queue ?? [])
        .filter((c) => c.status === 'queued' || c.status === 'processing' || c.status === 'resting_limit')
        .map((c) => `${c.id}:${c.status}:${c.action}:${c.quantity}:${c.budget_cap_usd ?? 0}`)
        .sort()
        .join('|'),
    [dashboard.compensation_queue]
  )
  const activeBotsReserveSig = useMemo(
    () =>
      (dashboard.bots ?? [])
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
  const [previewRetryTick, setPreviewRetryTick] = useState(0)
  const protectActiveBotReserve = dashboard.settings.protect_active_bot_reserve ?? true
  const stagedBuyReservedUsd = dashboard.summary.staged_buy_reserved_usd ?? 0
  const openOrdersCount = dashboard.summary.open_orders_count ?? 0
  const effectiveFreeCashUsd = dashboard.anti_default_guard?.effective_free_cash_usd ?? null
  const cashBlockActive = Boolean(dashboard.anti_default_guard?.cash_block_active)

  // Debounced live pre-trade preview
  useEffect(() => {
    if (!etfRequestable) {
      // Being deleted, or no longer in this account: never price (or keep submittable) a ghost ETF
      previewSeqRef.current += 1
      setPreviewLoading(false)
      setPreview(null)
      setPreviewSig('')
      setPreviewErr('')
      return
    }
    const parsedBudget = Number(budgetUsd)
    const parsedRatio = Number(sellRatioPct)
    const parsedSlip = Number(slippagePct)

    if (tradeAction === 'BUY' && (!Number.isFinite(parsedBudget) || parsedBudget < 50)) {
      previewSeqRef.current += 1
      setPreviewLoading(false)
      setPreview(null)
      setPreviewSig('')
      setPreviewErr(isTw ? '買進金額需至少 NT$50' : '買進金額需至少 $50 USD')
      return
    }
    if (
      tradeAction === 'SELL' &&
      (!Number.isFinite(parsedRatio) || parsedRatio <= 0 || parsedRatio > 100)
    ) {
      previewSeqRef.current += 1
      setPreviewLoading(false)
      setPreview(null)
      setPreviewSig('')
      setPreviewErr('賣出比例需介於 1% ～ 100%')
      return
    }
    if (!Number.isFinite(parsedSlip) || parsedSlip < 0 || parsedSlip > 5) {
      previewSeqRef.current += 1
      setPreviewLoading(false)
      setPreview(null)
      setPreviewSig('')
      setPreviewErr('滑價上限需介於 0% ～ 5%')
      return
    }

    const seq = ++previewSeqRef.current
    const targetId = etf.id
    const reqFormSig = planSig
    let alive = true
    let retryTimer: ReturnType<typeof setTimeout> | undefined
    const abort = new AbortController()
    setPreviewLoading(true)
    setPreviewErr('')

    const timer = setTimeout(() => {
      if (!isCustomEtfRequestable(acctId, targetId)) return
      api
        .previewCustomETFTrade(
          targetId,
          {
            action: tradeAction,
            budget_usd: tradeAction === 'BUY' ? parsedBudget : undefined,
            sell_ratio_pct: tradeAction === 'SELL' ? parsedRatio : undefined,
            tif: effTif,
            slippage_limit_pct: parsedSlip,
            note: tradeNote.trim(),
            queue_for_open: willQueueForOpen,
          },
          acctId,
          abort.signal
        )
        .then((res) => {
          if (alive && seq === previewSeqRef.current && res.etf_id === targetId) {
            setPreview(res)
            setPreviewSig(reqFormSig)
            setPreviewErr('')
            if (etfQuoteBlock(res, tradeAction)) retryTimer = setTimeout(() => setPreviewRetryTick(n => n + 1), 15_000)
          }
        })
        .catch((err) => {
          if (alive && seq === previewSeqRef.current) {
            setPreview(null)
            setPreviewSig('')
            setPreviewErr(orderNotice(err, undefined, '試算失敗，請檢查輸入後重試。'))
            retryTimer = setTimeout(() => setPreviewRetryTick((n) => n + 1), 15_000)
          }
        })
        .finally(() => {
          if (alive && seq === previewSeqRef.current) {
            setPreviewLoading(false)
          }
        })
    }, 180)

    return () => {
      alive = false
      clearTimeout(timer)
      clearTimeout(retryTimer)
      abort.abort()
    }
  }, [
    etfRequestable,
    etf.id,
    etf.updated_at,
    etf.market_value_usd,
    etf.total_shares,
    etf.open_orders_count,
    etf.queued_comps_count,
    etf.has_pending_resume,
    etf.has_cancellable_remainder,
    etf.has_unclear_orders,
    etf.needs_review_count,
    freeCash,
    dashboard.pools.broker_cash_usd,
    dashboard.pools.skimmed_cash_pool_usd,
    stagedBuyReservedUsd,
    openOrdersCount,
    effectiveFreeCashUsd,
    cashBlockActive,
    allActiveCompSig,
    activeBotsReserveSig,
    riskSettingsSig,
    protectActiveBotReserve,
    tradeAction,
    budgetUsd,
    sellRatioPct,
    effTif,
    slippagePct,
    tradeNote,
    willQueueForOpen,
    acctId,
    isTw,
    planSig,
    previewRetryTick,
  ])

  const controls = etfTradeControls(tradeAction, etf, preview?.etf_id === etf.id ? preview : null, etfComps)
  const previewIsFresh = Boolean(etfRequestable && currentPlan && currentPlan.tif === effTif &&
    !previewLoading && !previewErr)
  const quoteBlock = currentPlan && etfQuoteBlock(currentPlan, tradeAction)

  const canSubmitTrade = Boolean(
    previewIsFresh &&
      preview &&
      !tradeSubmitting &&
      !cancellingAllComps &&
      !cancellingCompId &&
      !killSwitch &&
      preview.executable_legs_count > 0 &&
      (tradeAction === 'SELL' || preview.sufficient_funds) &&
      !quoteBlock &&
      controls.allowed
  )

  const isStillValidContext = useTradeContext(acctId, JSON.stringify([
    planSig, effTif, tradeNote, etf.updated_at, preview?.total_buy_net_usd, preview?.total_sell_net_usd,
    controls.pendingResume, preview?.has_unclear_orders,
    preview?.legs.map(l => [l.symbol, l.action, l.planned_shares, l.limit_price]),
  ]), canSubmitTrade, onNotify)

  const handleSubmitTrade = async () => {
    if (tradeInFlightRef.current || !canSubmitTrade) {
      return
    }
    tradeInFlightRef.current = true
    try {
      await _handleSubmitTradeInner()
    } finally {
      tradeInFlightRef.current = false
    }
  }

  const _handleSubmitTradeInner = async () => {
    if (!preview || !previewIsFresh || tradeSubmitting || killSwitch) return
    if (preview.executable_legs_count <= 0) {
      onNotify('目前無可執行的成分股委託')
      return
    }
    if (!preview.sufficient_funds && tradeAction !== 'SELL') {
      onNotify(isTw ? '交割戶自由可用台幣不足' : '交割戶自由可用美元不足')
      return
    }

    const actZh = etfActionLabel[tradeAction]
    const estTotal =
      tradeAction === 'BUY'
        ? `預計實扣 ${fmtMoney(preview.total_buy_net_usd, ccy)}`
        : tradeAction === 'SELL'
        ? `預計實拿 ${fmtMoney(preview.total_sell_net_usd, ccy)}`
        : `賣出 ${fmtMoney(preview.total_sell_notional_usd, ccy)} ／ 買進 ${fmtMoney(
            preview.total_buy_notional_usd,
            ccy
          )}`

    if (!isPaper) {
      const rebalanceQueueNote =
        willQueueForOpen && !immediate && tradeAction === 'REBALANCE'
          ? `\n注意：開盤時若部分賣出成分股跳空低於底線，會掛在底價續等反彈（不撤單）；現金充足的買進成分股仍會依防違約安全閘門照常執行（可能先形成淨買進）。\n`
          : '\n'
      const ok = await dialog.confirm({
        title: willQueueForOpen
          ? `🕒 【${acctLabel}】預約開盤補償確認`
          : `⚠️ 【${acctLabel}】籃子下單確認`,
        message: willQueueForOpen
          ? `自組 ETF：${etf.ticker}（${etf.name}）\n` +
            `操作：${actZh}（共 ${preview.executable_legs_count} 檔成分股，限價 LMT / ${effTif}）\n` +
            `${estTotal}（預估費用 ${fmtMoney(preview.total_fees_usd, ccy)}）\n` +
            `預計於 ${opening} ${queueAction}，買進不高於上限、賣出不低於底線。${immediate ? '' : '未成交跨日續掛。'}\n` +
            `${rebalanceQueueNote}` +
            `確認將這組自組 ETF 籃子排入開盤補償佇列？`
          : `自組 ETF：${etf.ticker}（${etf.name}）\n` +
            `操作：${actZh}（共 ${preview.executable_legs_count} 檔成分股，限價 LMT / ${effTif}）\n` +
            `${estTotal}（預估費用 ${fmtMoney(preview.total_fees_usd, ccy)}）\n\n` +
            `確認送出這組成分股委託至券商？`,
        confirmText: willQueueForOpen ? '確認預約開盤' : '確認送出籃子委託',
        tone: acctId.includes('live') ? 'danger' : 'warning',
      })
      if (!ok) return
    }

    if (!isStillValidContext()) return
    if (!isCustomEtfRequestable(acctId, etf.id) || !isCustomEtfListFresh()) {
      onNotify('成分股資料已過期，本次未送出。請待畫面更新後重新確認。')
      void onRefresh().catch(() => onNotify('無法更新成分股，請檢查連線後重新整理。'))
      return
    }
    setTradeSubmitting(true)
    try {
      const { receipt, message } = await submitEtfOrder(
        etf,
        {
          action: tradeAction,
          budget_usd: tradeAction === 'BUY' ? Number(budgetUsd) : undefined,
          sell_ratio_pct: tradeAction === 'SELL' ? Number(sellRatioPct) : undefined,
          tif: effTif,
          slippage_limit_pct: Number(slippagePct),
          note: tradeNote.trim(),
          queue_for_open: willQueueForOpen,
        },
        acctId,
        tradeIdemRef,
        opening,
        preview
      )
      if (receipt) {
        setLastReceipt({ ...receipt, pendingKey: receipt.requiresReconciliation ? tradeIdemRef.current?.key : undefined })
        setTradeNote('')
      }
      setPreviewRetryTick(tick => tick + 1)
      onNotify(message)
    } finally {
      // A refresh error must not turn a confirmed partial fill into an unknown submission.
      await onRefresh().catch(() =>
        onNotify('畫面尚未更新，系統仍會自動核對成交。請重新整理後核對委託，勿重複下單。'))
      setTradeSubmitting(false)
    }
  }

  const refreshAfterCancel = async () => {
    if (prevEtfKeyRef.current === `${acctId}:${etf.id}`) {
      previewSeqRef.current++
      setPreview(null)
      setPreviewRetryTick(tick => tick + 1)
    }
    await onRefresh().catch(() => onNotify('預約與續送狀態尚未更新，請重新整理後核對，勿重複操作。'))
  }

  const containerCls =
    variant === 'terminal'
      ? 'flex h-full flex-col bg-[#121316]'
      : 'rounded-xl border border-[#22252C] bg-[#121316] p-4'

  const bodyPadCls = variant === 'terminal' ? 'flex-1 space-y-3 overflow-y-auto p-3.5' : 'space-y-3'

  return (
    <div className={containerCls}>
      {/* Header */}
      {variant === 'terminal' ? (
        <div className="flex items-center justify-between border-b border-[#22252C] px-3.5 py-2.5">
          <div className="flex items-center gap-1.5">
            <span className="rounded bg-violet-500/20 px-1.5 py-0.5 text-[10px] font-bold text-violet-300">
              自組 ETF
            </span>
            <h2 className="font-mono-num text-xs font-bold text-white">
              交易 {etf.ticker}
            </h2>
          </div>
          <div className="flex items-center gap-1.5">
            {onManageEtf && (
              <button
                type="button"
                onClick={() => onManageEtf(etf.id)}
                className="inline-flex items-center gap-1 rounded bg-[#1B1D22] px-2 py-0.5 text-[10px] font-medium text-[#B7BDC6] hover:bg-[#252830] hover:text-white"
              >
                <Edit3 className="h-3 w-3" /> 編輯成分股
              </button>
            )}
            {onDeleteEtf && (
              <button
                type="button"
                disabled={deletingEtf}
                onClick={() => void onDeleteEtf(etf.id)}
                className="inline-flex items-center gap-1 rounded bg-[#1B1D22] px-2 py-0.5 text-[10px] font-medium text-[#848E9C] hover:bg-[#F23645]/20 hover:text-[#F23645] disabled:opacity-40"
              >
                <Trash2 className="h-3 w-3" /> 刪除
              </button>
            )}
          </div>
        </div>
      ) : (
        <div className="mb-3 flex items-center justify-between">
          <h2 className="text-sm font-bold text-white">直接交易 ${etf.ticker}</h2>
          <span className="rounded bg-[#1B1D22] px-2 py-0.5 text-[10px] text-[#848E9C]">
            {isTw ? '台股整股＋零股籃子 (LMT)' : '美股整股限價籃子 (LMT)'}
          </span>
        </div>
      )}

      <div className={bodyPadCls}>
        {/* Action Tabs: BUY / SELL / REBALANCE */}
        <div className="grid grid-cols-3 gap-1.5 rounded-lg bg-[#0E1013] p-1">
          <button
            type="button"
            onClick={() => setTradeAction('BUY')}
            className={`flex items-center justify-center gap-1 rounded-md py-2 text-xs font-bold transition ${
              tradeAction === 'BUY'
                ? 'bg-[#00B578] text-white'
                : 'text-[#848E9C] hover:text-white'
            }`}
          >
            <ArrowDownLeft className="h-3.5 w-3.5" /> 買進
          </button>
          <button
            type="button"
            onClick={() => setTradeAction('SELL')}
            className={`flex items-center justify-center gap-1 rounded-md py-2 text-xs font-bold transition ${
              tradeAction === 'SELL'
                ? 'bg-[#F23645] text-white'
                : 'text-[#848E9C] hover:text-white'
            }`}
          >
            <ArrowUpRight className="h-3.5 w-3.5" /> 賣出
          </button>
          <button
            type="button"
            onClick={() => setTradeAction('REBALANCE')}
            className={`flex items-center justify-center gap-1 rounded-md py-2 text-xs font-bold transition ${
              tradeAction === 'REBALANCE'
                ? 'bg-[#F96A24] text-white'
                : 'text-[#848E9C] hover:text-white'
            }`}
          >
            <Scale className="h-3.5 w-3.5" /> 再平衡
          </button>
        </div>

        {/* Inputs per Action */}
        <div className="space-y-3 text-xs">
          {tradeAction === 'BUY' && (
            <div>
              <div className="mb-1 flex items-center justify-between text-[11px]">
                <span className="text-[#848E9C]">投入金額 ({ccy})</span>
                <span className="font-mono-num text-[#00B578]">
                  實際可下單{' '}
                  {cashBlockActive
                    ? `${fmtMoney(0, ccy)}（暫停買進）`
                    : fmtMoney(preview && tradeAction === 'BUY' ? preview.free_broker_cash_usd : freeCash, ccy)}
                </span>
              </div>
              {Number(preview?.active_bots_reserve_usd ?? 0) > 0 && (
                <div
                  className={`mb-1.5 flex items-center justify-between rounded px-2 py-1 text-[10px] ${
                    preview?.protect_active_bot_reserve !== false
                      ? 'border border-emerald-500/25 bg-emerald-500/8 text-emerald-300'
                      : 'border border-amber-500/25 bg-amber-500/8 text-amber-300'
                  }`}
                >
                  <span>
                    {preview?.protect_active_bot_reserve !== false
                      ? '🛡️ 已預留運行中機器人網格資金'
                      : '⚠️ 網格預備金保護已關閉（未鎖定）'}
                  </span>
                  <span className="font-mono-num font-semibold">
                    {fmtMoney(Number(preview?.active_bots_reserve_usd ?? 0), ccy)}
                  </span>
                </div>
              )}
              <input
                type="number"
                min={50}
                step={isTw ? 10000 : 100}
                value={budgetUsd}
                onChange={(e) => setBudgetUsd(e.target.value)}
                className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 font-mono-num text-sm font-bold text-white focus:border-[#F96A24] focus:outline-none"
              />
              <div className="mt-1.5 flex flex-wrap gap-1.5">
                {(isTw ? [50000, 100000, 300000] : [2000, 5000, 10000]).map((amt) => (
                  <button
                    key={amt}
                    type="button"
                    onClick={() => setBudgetUsd(String(amt))}
                    className="rounded border border-[#2B2F36] bg-[#16181D] px-2 py-0.5 font-mono-num text-[10px] text-[#B7BDC6] hover:border-[#F96A24] hover:text-white"
                  >
                    {fmtMoney(amt, ccy, 0)}
                  </button>
                ))}
                {[25, 50, 100].map((pct) => {
                  const effBuyCash = preview && tradeAction === 'BUY' ? preview.free_broker_cash_usd : freeCash
                  return (
                    <button
                      key={pct}
                      type="button"
                      onClick={() =>
                        setBudgetUsd(String(Math.max(Math.floor((effBuyCash * pct) / 100), 50)))
                      }
                      className="rounded border border-[#2B2F36] bg-[#16181D] px-2 py-0.5 font-mono-num text-[10px] text-[#B7BDC6] hover:border-[#00B578] hover:text-[#00B578]"
                    >
                      {pct === 100 ? '全現金' : `${pct}%`}
                    </button>
                  )
                })}
              </div>
            </div>
          )}

          {tradeAction === 'SELL' && (
            <div>
              <div className="mb-1 flex items-center justify-between text-[11px]">
                <span className="text-[#848E9C]">賣出持倉比例 (%)</span>
                <span className="font-mono-num text-white">
                  持倉 {fmtMoney(etf.market_value_usd, ccy)}
                </span>
              </div>
              <input
                type="number"
                min={1}
                max={100}
                step={5}
                value={sellRatioPct}
                onChange={(e) => setSellRatioPct(e.target.value)}
                className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 font-mono-num text-sm font-bold text-white focus:border-[#F23645] focus:outline-none"
              />
              <div className="mt-1.5 flex gap-1.5">
                {[25, 50, 75, 100].map((pct) => (
                  <button
                    key={pct}
                    type="button"
                    onClick={() => setSellRatioPct(String(pct))}
                    className="flex-1 rounded border border-[#2B2F36] bg-[#16181D] py-1 font-mono-num text-[11px] font-semibold text-[#B7BDC6] hover:border-[#F23645] hover:text-white"
                  >
                    {pct === 100 ? '全清倉' : `${pct}%`}
                  </button>
                ))}
              </div>
            </div>
          )}

          {tradeAction === 'REBALANCE' && (
            <div className="rounded-lg border border-[#F96A24]/30 bg-[#1A1410] p-2.5 text-[11px] leading-relaxed text-[#E5C8B3]">
              系統自動計算成分股權重偏離（目前最大偏離{' '}
              <span className="font-mono-num font-bold text-white">
                {etf.max_abs_drift_pct.toFixed(1)}%
              </span>
              ）：先賣出超重成分股，再買進低配成分股。
              {!isPaper && (
                <div className="mt-1 text-amber-300">
                  ⚠️ 實盤／模擬盤賣單非即時入帳，買單將嚴格檢查現有自由{isTw ? '台幣' : '美元'}，絕不預支未交割賣款。
                </div>
              )}
              {Number(preview?.active_bots_reserve_usd ?? 0) > 0 && (
                <div
                  className={`mt-1.5 flex items-center justify-between rounded px-2 py-1 text-[10px] ${
                    preview?.protect_active_bot_reserve !== false
                      ? 'border border-emerald-500/25 bg-emerald-500/8 text-emerald-300'
                      : 'border border-amber-500/25 bg-amber-500/8 text-amber-300'
                  }`}
                >
                  <span>
                    {preview?.protect_active_bot_reserve !== false
                      ? '🛡️ 已預留運行中機器人網格資金'
                      : '⚠️ 網格預備金保護已關閉（未鎖定）'}
                  </span>
                  <span className="font-mono-num font-semibold">
                    {fmtMoney(Number(preview?.active_bots_reserve_usd ?? 0), ccy)}
                  </span>
                </div>
              )}
            </div>
          )}

          {/* TIF & Slippage */}
          <div className="grid grid-cols-2 gap-2">
            <div>
              <label className="mb-1 block text-[11px] text-[#848E9C]">效期 (TIF)</label>
              <div className="flex gap-1">
                {tifOptions.map((t) => (
                  <button
                    key={t}
                    type="button"
                    onClick={() => setTif(t)}
                    aria-pressed={effTif === t}
                    className={`flex-1 rounded-md border py-1.5 font-mono-num text-[11px] font-semibold ${
                      effTif === t
                        ? 'border-[#F96A24] bg-[#F96A24]/15 text-[#F96A24]'
                        : 'border-[#2B2F36] bg-[#1B1D22] text-[#848E9C]'
                    }`}
                  >
                    {t === 'ROD' && tifOptions.length === 1 ? 'ROD（當日有效）' : t}
                  </button>
                ))}
              </div>
            </div>
            <div>
              <label className="mb-1 block text-[11px] text-[#848E9C]">限價滑價保護 (%)</label>
              <input
                type="number"
                min={0}
                max={5}
                step={0.1}
                value={slippagePct}
                onChange={(e) => setSlippagePct(e.target.value)}
                className="w-full rounded-md border border-[#2B2F36] bg-[#1B1D22] px-2.5 py-1.5 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
              />
            </div>
          </div>

          {isTw && (preopen || willQueueForOpen) && (
            <div className="text-[11px] leading-relaxed text-amber-300">
              {twEtfQueueHint}
              {preopen && immediate && ` 已選 ${effTif}，預計於 ${opening} 送出。`}
            </div>
          )}

          {/* Optional Note */}
          <input
            type="text"
            maxLength={80}
            value={tradeNote}
            onChange={(e) => setTradeNote(e.target.value)}
            placeholder="備註（選填，寫入歷史委託明細）"
            className="w-full rounded-md border border-[#2B2F36] bg-[#1B1D22] px-2.5 py-1.5 text-xs text-white placeholder:text-[#5E6673] focus:border-[#F96A24] focus:outline-none"
          />
        </div>

        {/* Live Pre-Trade Preview */}
        <div className="rounded-lg border border-[#22252C] bg-[#0E1013] p-3">
          <div className="mb-2 flex items-center justify-between text-[11px]">
            <span className="font-bold text-[#EAECEF]">
              {isTw ? '成分股整股＋零股拆單與手續費試算' : '成分股整股拆單與手續費試算'}
            </span>
            {previewLoading && (
              <span className="inline-flex items-center gap-1 text-[#848E9C]">
                <RefreshCw className="h-3 w-3 animate-spin" /> 試算中
              </span>
            )}
          </div>

          {previewErr ? (
            <div className="text-xs text-[#FF7882]">{previewErr}</div>
          ) : preview ? (
            <div className="space-y-2">
              <div className="max-h-48 space-y-1 overflow-y-auto pr-0.5">
                {preview.legs.map((lg) => (
                  <div
                    key={`${lg.symbol}-${lg.action}`}
                    className="rounded bg-[#15171C] px-2 py-1.5 font-mono-num text-[11px]"
                  >
                    <div className="flex items-center justify-between gap-2">
                      <div className="flex min-w-0 items-center gap-1.5">
                        <span
                          className={`rounded px-1 py-0.5 text-[9px] font-bold ${
                            lg.action === 'BUY'
                              ? 'bg-[#00B578]/20 text-[#00B578]'
                              : lg.action === 'SELL'
                              ? 'bg-[#F23645]/20 text-[#FF7882]'
                              : 'bg-[#22252C] text-[#848E9C]'
                          }`}
                        >
                          {lg.action === 'BUY' ? '買' : lg.action === 'SELL' ? '賣' : '不動'}
                        </span>
                        <span className="font-bold text-white">{lg.symbol}</span>
                        <span className="truncate text-[10px] text-[#848E9C]">
                          {lg.target_weight_pct}%
                        </span>
                      </div>
                      {lg.planned_shares > 0 ? (
                        <div className="text-right">
                          <span className="font-bold text-white">
                            {lg.planned_shares.toLocaleString()} 股 @ {fmtPrice(lg.limit_price, ccy)}
                          </span>
                          <span className="ml-1 text-[10px] text-[#848E9C]">
                            ({fmtMoney(lg.estimated_notional_usd, ccy, isTw ? 0 : 2)})
                          </span>
                        </div>
                      ) : (
                        <span className="truncate text-[10px] text-[#848E9C]">
                          {orderNotice(lg.skipped_reason, undefined, '略過')}
                        </span>
                      )}
                    </div>
                    {isTw && lg.planned_shares > 0 && lg.tw_lot_summary_zh && (
                      <div className="mt-0.5 flex items-center justify-between text-[10px] text-[#848E9C]">
                        <span className="truncate">{lg.tw_lot_summary_zh}</span>
                      </div>
                    )}
                  </div>
                ))}
              </div>

              {/* Totals */}
              <div className="space-y-1 border-t border-[#22252C] pt-2 font-mono-num text-[11px]">
                {preview.total_buy_notional_usd > 0 && (
                  <div className="flex justify-between">
                    <span className="text-[#848E9C]">預估買進金額</span>
                    <span className="text-white">
                      {fmtMoney(preview.total_buy_notional_usd, ccy)}
                    </span>
                  </div>
                )}
                {preview.total_sell_notional_usd > 0 && (
                  <div className="flex justify-between">
                    <span className="text-[#848E9C]">預估賣出金額</span>
                    <span className="text-white">
                      {fmtMoney(preview.total_sell_notional_usd, ccy)}
                    </span>
                  </div>
                )}
                <div className="flex justify-between">
                  <span className="text-[#848E9C]">
                    {isTw ? '合計預估手續費＋證交稅' : '合計預估手續費＋規費'}
                  </span>
                  <span className="text-amber-300">
                    {fmtMoney(preview.total_fees_usd, ccy)}
                  </span>
                </div>
                {tradeAction === 'BUY' && (
                  <>
                    <div className="flex justify-between font-bold">
                      <span className="text-[#EAECEF]">
                        {isTw ? '預計實扣台幣' : '預計實扣美元'}
                      </span>
                      <span className="text-[#00B578]">
                        {fmtMoney(preview.total_buy_net_usd, ccy)}
                      </span>
                    </div>
                    <div className="flex justify-between text-[10px] text-[#848E9C]">
                      <span>{isTw ? '不足 1 股零頭未動用（留在交割戶）' : '整股找零未動用（留在交割戶）'}</span>
                      <span>{fmtMoney(preview.unallocated_cash_usd, ccy)}</span>
                    </div>
                  </>
                )}
                {tradeAction === 'SELL' && (
                  <div className="flex justify-between font-bold">
                    <span className="text-[#EAECEF]">
                      {isTw ? '預計實拿台幣' : '預計實拿美元'}
                    </span>
                    <span className="text-[#00B578]">
                      {fmtMoney(preview.total_sell_net_usd, ccy)}
                    </span>
                  </div>
                )}
              </div>

              {preview.warnings.length > 0 && (
                <div className="space-y-1.5 rounded border border-amber-500/35 bg-amber-950/30 p-2 text-[11px] text-amber-200">
                  {preview.warnings.map((w, i) => (
                    <div key={i} className="flex items-start gap-1.5">
                      <AlertTriangle className="mt-0.5 h-3.5 w-3.5 shrink-0 text-amber-400" />
                      <span>{orderNotice(w, undefined, '請先核對成分股、成交與可用餘額。')}</span>
                    </div>
                  ))}
                  {preview.anti_default_block_code === 'cash_mismatch' && isLive && (
                    <div className="flex flex-wrap items-center justify-end gap-1.5 pt-1">
                      <button
                        type="button"
                        onClick={() =>
                          onOpenCashDeficitAck ? onOpenCashDeficitAck() : setLocalDeficitAckOpen(true)
                        }
                        className="rounded-md bg-[#F96A24] px-2.5 py-1 text-[11px] font-bold text-white hover:bg-[#FF7A38]"
                      >
                        填寫原因並解除警示
                      </button>
                    </div>
                  )}
                </div>
              )}
            </div>
          ) : (
            <div className="text-xs text-[#848E9C]">等待輸入交易條件...</div>
          )}
        </div>

        {quoteBlock && <div role="status" className="text-xs text-amber-300">{quoteBlock}</div>}

        {tradeAction === 'SELL' && previewIsFresh && (controls.sellBlock || controls.pendingResume) && (
          <div className="text-xs text-amber-300">
            {controls.sellBlock || '賣出會取消原籃子的續送計畫，已送出的委託不會一併撤銷。'}
          </div>
        )}

        {/* Off-Hours RTH Open Compensation Switch */}
        {isOffHours && (
          <label className="flex cursor-pointer items-start gap-2 rounded-lg border border-amber-500/35 bg-amber-500/8 p-2.5 text-[11px]">
            <input
              type="checkbox"
              checked={willQueueForOpen}
              disabled={forceQueueOffHours || (preopen && immediate)}
              onChange={(e) => setQueueForOpen(e.target.checked)}
              className="mt-0.5 accent-[#F96A24]"
            />
            <div className="min-w-0 flex-1">
              <div className="flex items-center gap-1 font-semibold text-amber-300">
                <Clock className="h-3.5 w-3.5 shrink-0" />
                排隊待 {opening} {queueAction}
              </div>
              <div className="mt-0.5 text-[10px] leading-relaxed text-[#848E9C]">
                {forceQueueOffHours || (preopen && immediate)
                  ? '系統會自動預約。' : '勾選可測試開盤排隊，未勾選則立即進行紙上模擬。'}
                買進上限 +{maxBuyGapChasePct}%、賣出底線 -{maxSellGapDropPct}%。
                {!immediate && '跳空時掛在上限或底價等待成交。'}
              </div>
            </div>
          </label>
        )}

        {/* Submit Button */}
        <button
          type="button"
          disabled={!canSubmitTrade}
          onClick={handleSubmitTrade}
          className={`w-full rounded-lg py-2.5 text-xs font-extrabold text-white transition disabled:cursor-not-allowed disabled:opacity-40 ${
            willQueueForOpen
              ? 'bg-[#F96A24] hover:bg-[#FF7A38]'
              : tradeAction === 'BUY'
              ? 'bg-[#00B578] hover:bg-[#00C985]'
              : tradeAction === 'SELL'
              ? 'bg-[#F23645] hover:bg-[#FF4958]'
              : 'bg-[#F96A24] hover:bg-[#FF7A38]'
          }`}
        >
          {tradeSubmitting
            ? willQueueForOpen
              ? '排入開盤補償佇列中...'
              : '籃子委託送單中...'
            : killSwitch
            ? '急停中（已禁止送單）'
            : willQueueForOpen
            ? `預約開盤補償：${
                tradeAction === 'BUY' ? '買進' : tradeAction === 'SELL' ? '賣出' : '再平衡'
              } ${etf.ticker}（${preview?.executable_legs_count ?? 0} 檔）`
            : tradeAction === 'BUY'
            ? `一鍵買進 ${etf.ticker}（${preview?.executable_legs_count ?? 0} 檔）`
            : tradeAction === 'SELL'
            ? `一鍵賣出 ${etf.ticker}（${preview?.executable_legs_count ?? 0} 檔）`
            : `執行 ${etf.ticker} 再平衡（${preview?.executable_legs_count ?? 0} 檔）`}
        </button>

        {controls.showCancel && (
          <div className="rounded-lg border border-amber-500/35 bg-[#19150E] p-3 text-xs">
            <div className="flex items-center justify-between gap-2">
              <span className="flex items-center gap-1.5 font-bold text-amber-300">
                <Clock className="h-3.5 w-3.5" />
                {controls.pendingResume && '有待續送計畫'}
                {controls.queued > 0 && `預約開盤補償單（${controls.queued} 筆）`}
                {controls.hasRem && '待核對委託仍有餘股'}
              </span>
              <button
                type="button"
                disabled={tradeSubmitting || cancellingAllComps || !!cancellingCompId || !controls.canCancel}
                onClick={async () => {
                  setCancellingAllComps(true)
                  try {
                    const { outcome } = await api.cancelCustomETFCompensations(etf.id, acctId, controls.pendingResume)
                    setLastReceipt(current => receiptAfterEtfCancel(current, lastReceipt, outcome.changed))
                    onNotify(`${etf.ticker} ${outcome.message}`)
                  } catch (e) {
                    onNotify(`${etf.ticker} 取消排隊或續送未確認。${orderNotice(e)} 系統會自動更新，請核對預約清單與歷史委託。`)
                  } finally {
                    await refreshAfterCancel()
                    setCancellingAllComps(false)
                  }
                }}
                className="rounded border border-amber-500/40 bg-amber-950/50 px-2 py-0.5 text-[10px] font-semibold text-amber-200 hover:bg-amber-900/60 disabled:opacity-40"
              >
                {cancellingAllComps ? '取消中…' : controls.hasRem && !controls.queued && !controls.pendingResume
                  ? '中止餘股續送' : '取消預約與續送'}
              </button>
            </div>
            {controls.hasRem && (
              <p className="mt-2 text-amber-100">
                待核對的委託只會中止尚未送出的餘股續送，不會撤銷已送出的委託。系統會繼續核對成交結果。
              </p>
            )}
            <div className="mt-2 max-h-36 space-y-1 overflow-y-auto pr-0.5">
              {etfComps.map((c) => (
                <div
                  key={c.id}
                  className="flex items-center justify-between gap-2 rounded bg-[#14120D] px-2 py-1.5 font-mono-num text-[11px]"
                >
                  <div className="min-w-0 flex-1 truncate">
                    <span
                      className={`mr-1 rounded px-1 py-0.5 text-[9px] font-bold ${
                        c.action === 'BUY'
                          ? 'bg-[#00B578]/20 text-[#00B578]'
                          : 'bg-[#F23645]/20 text-[#FF7882]'
                      }`}
                    >
                      {c.action === 'BUY' ? '買' : '賣'}
                    </span>
                    <span className="font-bold text-white">{c.symbol}</span>{' '}
                    <span className="text-[#EAECEF]">{c.quantity} 股</span>
                    {c.basket_budget_usd != null && (
                      <div className="mt-0.5 whitespace-normal text-[10px] text-[#B7BDC6]">
                        本筆上限 {fmtMoney(c.budget_cap_usd, ccy)}，整組共用預算 {fmtMoney(c.basket_budget_usd, ccy)}
                      </div>
                    )}
                  </div>
                  {c.status === 'queued' && (
                    <button
                      type="button"
                      disabled={tradeSubmitting || cancellingAllComps || !!cancellingCompId}
                      onClick={async () => {
                        setCancellingCompId(c.id)
                        try {
                          const result = await api.cancelCompensation(c.id, acctId)
                          if (result?.id !== c.id || result.status !== 'cancelled_user') {
                            throw new Error('未收到相符的取消回執，請核對最新預約清單。')
                          }
                          setLastReceipt(current => receiptAfterEtfCancel(current, lastReceipt, true, c.id))
                          onNotify(`已取消 ${c.symbol} 預約開盤補償單`)
                        } catch (e) {
                          onNotify(`取消預約尚未確認。${orderNotice(e)}`)
                        } finally {
                          await refreshAfterCancel()
                          setCancellingCompId(null)
                        }
                      }}
                      className="rounded bg-[#22252C] p-1 text-[#B7BDC6] hover:text-white disabled:opacity-40"
                      title="取消此筆預約"
                    >
                      <X className="h-3 w-3" />
                    </button>
                  )}
                </div>
              ))}
            </div>
          </div>
        )}

        {/* Last Execution Receipt */}
        {lastReceipt && lastReceipt.etfId === etf.id && (
          <div
            role="status"
            className={`rounded-lg border p-2.5 text-[11px] ${
              lastReceipt.warning
                ? 'border-amber-500/45 bg-amber-950/30 text-amber-200'
                : lastReceipt.pending
                ? 'border-amber-500/35 bg-[#17140E] text-amber-100'
                : 'border-[#00B578]/35 bg-[#0E1E18] text-[#C8F2E2]'
            }`}
          >
            <div className="flex items-center justify-between gap-2 font-bold">
              <span className="inline-flex flex-wrap items-center gap-1">
                {lastReceipt.warning ? (
                  <AlertTriangle className="h-3.5 w-3.5 shrink-0 text-amber-400" />
                ) : lastReceipt.pending ? (
                  <Clock className="h-3.5 w-3.5 shrink-0 text-amber-400" />
                ) : (
                  <CheckCircle2 className="h-3.5 w-3.5 text-[#00B578]" />
                )}
                {lastReceipt.summary}
                {lastReceipt.replay && (
                  <span className="rounded bg-sky-500/20 px-1.5 py-0.5 text-[9px] text-sky-300">
                    原委託最新狀態
                  </span>
                )}
              </span>
              <button
                type="button"
                onClick={() => setLastReceipt(null)}
                aria-label="關閉委託回報"
                className="text-[#848E9C] hover:text-white"
              >
                <X className="h-3 w-3" />
              </button>
            </div>
            <div className="mt-1 font-mono-num font-semibold">{lastReceipt.quantities}</div>
            {lastReceipt.budget != null && (
              <div className="mt-1 font-mono-num">整組共用預算 {fmtMoney(lastReceipt.budget, ccy)}</div>
            )}
            <div className="mt-1 text-[10px] opacity-90">{lastReceipt.guidance}</div>
            {lastReceipt.rows.length > 0 && (
              <div className="mt-1.5 max-h-32 space-y-1 overflow-y-auto">
                {lastReceipt.rows.map(({ leg: lg, text }, i) => (
                  <div
                    key={`${lg.symbol}-${i}`}
                    className="flex flex-wrap items-center justify-between gap-x-2 gap-y-1 rounded bg-[#15171C] px-2 py-1 font-mono-num text-[10px]"
                  >
                    <span className="text-white">
                      {lg.symbol} {lg.action === 'BUY' ? '買' : lg.action === 'SELL' ? '賣' : ''}
                      {lg.quantity != null && ` ${lg.quantity.toLocaleString('zh-TW')} 股`}
                      {lg.fill_price != null ? `，成交均價 ${fmtPrice(lg.fill_price, ccy)}`
                        : lg.limit_price != null && `，限價 ${fmtPrice(lg.limit_price, ccy)}`}
                    </span>
                    <span className="max-w-full rounded bg-[#22252C] px-1.5 py-0.5 text-[10px] break-words text-[#B7BDC6]">
                      {text}
                    </span>
                  </div>
                ))}
              </div>
            )}
          </div>
        )}
      </div>

      {/* Main Account Footer (exact match to RightTradePanel in Terminal mode) */}
      {showMainAccountFooter && (
        <div className="border-t border-[#22252C] bg-[#0E1013] px-3.5 py-2.5 text-[11px]">
          <div className="mb-1.5 flex items-center justify-between">
            <span className="flex items-center gap-1 font-semibold text-[#EAECEF]">
              <Landmark className="h-3.5 w-3.5 text-[#F96A24]" />
              主帳戶資金
            </span>
            {onOpenWallet && (
              <button
                type="button"
                onClick={onOpenWallet}
                className="text-[10px] font-semibold text-[#F96A24] hover:underline"
              >
                資金錢包 →
              </button>
            )}
          </div>
          <div className="space-y-1 font-mono-num">
            <div className="flex justify-between">
              <span className="text-[#848E9C]">實際可下單自由現金</span>
              <span className="font-semibold text-white">
                {cashBlockActive
                  ? `${fmtMoney(0, ccy)}（暫停買進）`
                  : fmtMoney(preview && tradeAction === 'BUY' ? preview.free_broker_cash_usd : freeCash, ccy)}
              </span>
            </div>
            <div className="flex justify-between">
              <span className="text-[#848E9C]">本 ETF 持倉市值</span>
              <span className="text-[#EAECEF]">
                {fmtMoney(etf.market_value_usd, ccy)}
                {etf.market_value_usd > 0 && (
                  <span className="ml-1 text-[10px] text-[#848E9C]">
                    (≈ {fmtAltMoney(etf.market_value_usd, ccy, fxRate)})
                  </span>
                )}
              </span>
            </div>
            <div className="flex justify-between">
              <span className="text-[#848E9C]">本 ETF 未實現損益</span>
              <span className={`font-semibold ${colors.pnlText(etf.unrealized_pnl_usd)}`}>
                {etf.total_shares > 0
                  ? fmtSignedMoney(etf.unrealized_pnl_usd, ccy)
                  : '—'}
              </span>
            </div>
          </div>
        </div>
      )}

      {!onOpenCashDeficitAck && isLive && (
        <CashDeficitAckModal
          open={localDeficitAckOpen}
          onClose={() => setLocalDeficitAckOpen(false)}
          accountId={acctId}
          accountLabel={acctLabel}
          currency={ccy}
          skimmedPool={dashboard.pools.skimmed_cash_pool_usd}
          brokerCash={brokerCashForReview(dashboard.reconciliation)}
          localExpected={dashboard.reconciliation?.cash?.local_expected_broker_usd ?? null}
          diffAmount={
            dashboard.reconciliation?.cash?.adjusted_diff_usd ??
            dashboard.reconciliation?.cash?.diff_usd ??
            null
          }
          twT0Unconfirmed={Boolean(isTw && dashboard.reconciliation?.cash?.tw_t0_debit_unconfirmed)}
          twT0PendingAmount={dashboard.reconciliation?.cash?.tw_t0_pending_amount_twd ?? null}
          twT0PendingSide={dashboard.reconciliation?.cash?.tw_t0_pending_side ?? ''}
          onRefresh={onRefresh}
          onAcknowledged={async (res) => {
            await onRefresh(res.reconciliation)
            onNotify(res.message)
          }}
        />
      )}
    </div>
  )
}
