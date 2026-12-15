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
import {
  api,
  clearPendingOrderKey,
  getOrCreatePendingOrderKey,
  isAmbiguousOrderError,
  isDefiniteRejectionError,
  markPendingOrderUnknown,
} from '../api'
import type {
  CustomETFItem,
  CustomETFTradePreview,
  CustomETFTradeResult,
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
import { resolveEffectiveFreeCash } from '../utils/cashDisplay'
import { orderCheckPlace, queuedExecution } from '../utils/marketCopy'
import { isCustomEtfRequestable, useCustomEtfRequestable } from '../utils/liveCustomEtfs'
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
  onRefresh: () => Promise<void>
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
  const [lastReceipt, setLastReceipt] = useState<CustomETFTradeResult | null>(null)
  const [cancellingCompId, setCancellingCompId] = useState<string | null>(null)
  const [cancellingAllComps, setCancellingAllComps] = useState<boolean>(false)
  const [localDeficitAckOpen, setLocalDeficitAckOpen] = useState<boolean>(false)

  useEffect(() => {
    setLocalDeficitAckOpen(false)
  }, [acctId])

  const willQueueForOpen = forceQueueOffHours || (isOffHours && queueForOpen)
  const effTif: TifType = isTw
    ? ['ROD', 'IOC', 'FOK'].includes(tif)
      ? tif
      : 'ROD'
    : ['DAY', 'ATC'].includes(tif)
    ? tif
    : 'DAY'

  const etfRequestable = useCustomEtfRequestable(acctId, etf.id)
  const previewSeqRef = useRef(0)
  const tradeInFlightRef = useRef(false)
  const tradeIdemRef = useRef<{ sig: string; key: string } | null>(null)
  const prevEtfKeyRef = useRef<string>(`${acctId}:${etf.id}`)
  const prevIsTwRef = useRef<boolean>(isTw)
  const appliedActionSeqRef = useRef<number>(0)

  // Keep TIF & default budget aligned when switching US <-> TW accounts
  useEffect(() => {
    if (prevIsTwRef.current !== isTw) {
      prevIsTwRef.current = isTw
      setTif(isTw ? 'ROD' : 'DAY')
      setBudgetUsd(isTw ? '100000' : '5000')
    } else if (isTw && !['ROD', 'IOC', 'FOK'].includes(tif)) {
      setTif('ROD')
    } else if (!isTw && !['DAY', 'ATC'].includes(tif)) {
      setTif('DAY')
    }
  }, [isTw, tif])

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
      tradeIdemRef.current = null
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
          c.bot_id === etf.id &&
          (c.status === 'queued' || c.status === 'processing')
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

  const currentFormSig = [
    acctId,
    etf.id,
    tradeAction,
    tradeAction === 'BUY' ? budgetUsd : '',
    tradeAction === 'SELL' ? sellRatioPct : '',
    effTif,
    slippagePct,
    willQueueForOpen ? 'Q' : 'N',
  ].join('|')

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
    const reqFormSig = currentFormSig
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
          }
        })
        .catch((err) => {
          if (alive && seq === previewSeqRef.current) {
            setPreview(null)
            setPreviewSig('')
            setPreviewErr((err as Error).message || '試算失敗')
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
    currentFormSig,
    previewRetryTick,
  ])

  const hasProcessingComp = etfComps.some((c) => c.status === 'processing')
  const hasQueuedBuyComp = etfComps.some((c) => c.action === 'BUY')
  const previewIsFresh = Boolean(preview && previewSig === currentFormSig && !previewLoading)

  const canSubmitTrade = Boolean(
    previewIsFresh &&
      preview &&
      !tradeSubmitting &&
      !killSwitch &&
      preview.executable_legs_count > 0 &&
      (tradeAction === 'SELL' || preview.sufficient_funds) &&
      (isPaper || !preview.has_untradable_quotes) &&
      (tradeAction === 'BUY'
        ? etf.needs_review_count === 0 && !hasProcessingComp
        : tradeAction === 'SELL'
        ? preview.open_orders_count === 0 && !hasProcessingComp && !hasQueuedBuyComp
        : preview.open_orders_count === 0 &&
          etfComps.length === 0 &&
          (preview.queued_comps_count ?? 0) === 0)
  )

  const handleSubmitTrade = async () => {
    if (tradeInFlightRef.current || !preview || !previewIsFresh || tradeSubmitting || killSwitch) {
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

    const actZh =
      tradeAction === 'BUY' ? '買進' : tradeAction === 'SELL' ? '賣出' : '再平衡'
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
        willQueueForOpen && tradeAction === 'REBALANCE'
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
            `預計執行：${marketSession?.next_rth_exec_tw || (isTw ? '下次台股開盤' : '下次美股開盤')}（${isTw ? '08:30 起直接掛真實 ROD 限價單' : '開盤緩衝後送出限價單'}；買進不高於上限、賣出不低於底線，跳空不撤單、未成交跨日續掛）\n` +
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

    const parsedBudget = Number(budgetUsd)
    const parsedRatio = Number(sellRatioPct)
    const parsedSlip = Number(slippagePct)
    const reqSig = [
      acctId,
      etf.id,
      tradeAction,
      tradeAction === 'BUY' ? parsedBudget.toFixed(2) : '',
      tradeAction === 'SELL' ? parsedRatio.toFixed(2) : '',
      effTif,
      parsedSlip.toFixed(2),
    ].join('|')
    const etfSummary = `自組 ETF ${etf.ticker} ${actZh}`
    const idemKey = getOrCreatePendingOrderKey('etf', acctId, reqSig, 'etftrade', etfSummary)
    tradeIdemRef.current = { sig: reqSig, key: idemKey }

    setTradeSubmitting(true)
    try {
      const res = await api.tradeCustomETF(
        etf.id,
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
        idemKey
      )
      if (res.unknown_count > 0 || res.unknown) {
        markPendingOrderUnknown(
          'etf',
          acctId,
          reqSig,
          etfSummary,
          res.message || `籃子含狀態不明委託，請核對${orderCheckPlace(acctId)}`,
          idemKey
        )
      } else {
        clearPendingOrderKey('etf', acctId, reqSig)
        tradeIdemRef.current = null
      }
      setLastReceipt(res)
      setTradeNote('')
      const replayTag = res.idempotent_replay ? '（重送回放）' : ''
      const plannedCnt = res.planned_count || res.legs.length
      const skippedCnt = res.skipped_count || 0
      const partialCancelledCnt = res.partial_cancelled_count || 0
      const isAborted = Boolean(res.aborted_reason) || skippedCnt > 0
      if (res.queued) {
        const queuedCnt = res.queued_count ?? plannedCnt
        if (
          res.idempotent_replay &&
          (res.filled_count > 0 ||
            res.submitted_count > 0 ||
            res.cancelled_count > 0 ||
            res.rejected_count > 0 ||
            skippedCnt > 0)
        ) {
          onNotify(
            `🕒 自組 ETF $${res.ticker} ${actZh}${replayTag}目前狀態：待開盤/待機 ${queuedCnt}｜成交 ${res.filled_count}｜送出 ${res.submitted_count}｜取消 ${res.cancelled_count}｜拒單 ${res.rejected_count}｜失敗 ${skippedCnt}`
          )
        } else {
          onNotify(
            `🕒 自組 ETF $${res.ticker} ${actZh}${replayTag}已排入開盤補償佇列（共 ${queuedCnt} 檔，預計 ${
              res.scheduled_open_tw || marketSession?.next_rth_exec_tw || '開盤後'
            } 自動執行）`
          )
        }
      } else if (res.unknown_count > 0 || res.unknown) {
        onNotify(
          `⚠️ 自組 ETF ${res.ticker}${replayTag} 含 ${res.unknown_count} 筆狀態不明委託（略過 ${skippedCnt} 筆），請立即至${orderCheckPlace(acctId)}核對！`
        )
      } else if (isAborted) {
        onNotify(
          `⚠️ 自組 ETF ${res.ticker} ${actZh}${replayTag}中途已中止（原計畫 ${plannedCnt} 檔：成交 ${res.filled_count}｜送出 ${res.submitted_count}｜未送/略過 ${skippedCnt}｜取消 ${res.cancelled_count}｜拒單 ${res.rejected_count}）`
        )
      } else if (
        res.filled_count === plannedCnt &&
        plannedCnt > 0 &&
        res.submitted_count === 0 &&
        res.rejected_count === 0 &&
        res.cancelled_count === 0 &&
        partialCancelledCnt === 0
      ) {
        onNotify(
          `自組 ETF ${res.ticker} ${actZh}${replayTag}已全數成交（共 ${res.filled_count}/${plannedCnt} 檔成分股）`
        )
      } else if (res.submitted_count > 0) {
        onNotify(
          `自組 ETF ${res.ticker} ${actZh}${replayTag}已送出 ${res.submitted_count}/${plannedCnt} 筆${isPaper ? '模擬委託' : '至券商'}（成交 ${res.filled_count}｜拒單 ${res.rejected_count}），等待回報入帳`
        )
      } else {
        onNotify(
          `自組 ETF ${res.ticker} ${actZh}${replayTag}結果（計畫 ${plannedCnt}：成交 ${res.filled_count}｜部分成交撤單 ${partialCancelledCnt}｜送出 ${res.submitted_count}｜取消 ${res.cancelled_count}｜拒單 ${res.rejected_count}）`
        )
      }
      await onRefresh()
    } catch (e) {
      if (isDefiniteRejectionError(e)) {
        clearPendingOrderKey('etf', acctId, reqSig)
        tradeIdemRef.current = null
        await onRefresh()
        onNotify(`自組 ETF ${actZh}失敗：${(e as Error).message}`)
      } else {
        markPendingOrderUnknown('etf', acctId, reqSig, etfSummary, (e as Error).message, idemKey)
        await onRefresh()
        onNotify(
          isAmbiguousOrderError(e)
            ? `⚠️ ${(e as Error).message}`
            : `⚠️ 自組 ETF ${actZh}結果不明（${(e as Error).message}），切勿重複送單！請檢查${orderCheckPlace(acctId)}`
        )
      }
    } finally {
      setTradeSubmitting(false)
    }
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
              <div className={isTw ? 'grid grid-cols-1 gap-1' : 'grid grid-cols-2 gap-1'}>
                {(isTw ? (['ROD'] as const) : (['DAY', 'ATC'] as const)).map((t) => (
                  <button
                    key={t}
                    type="button"
                    onClick={() => setTif(t)}
                    className={`rounded-md border py-1.5 font-mono-num text-[11px] font-semibold ${
                      tif === t
                        ? 'border-[#F96A24] bg-[#F96A24]/15 text-[#F96A24]'
                        : 'border-[#2B2F36] bg-[#1B1D22] text-[#848E9C]'
                    }`}
                  >
                    {isTw ? 'ROD（當日有效）' : t}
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
                          {lg.skipped_reason || '略過'}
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
                      <span>{w}</span>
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

        {/* Off-Hours RTH Open Compensation Switch */}
        {isOffHours && (
          <label className="flex cursor-pointer items-start gap-2 rounded-lg border border-amber-500/35 bg-amber-500/8 p-2.5 text-[11px]">
            <input
              type="checkbox"
              checked={willQueueForOpen}
              disabled={forceQueueOffHours}
              onChange={(e) => setQueueForOpen(e.target.checked)}
              className="mt-0.5 accent-[#F96A24]"
            />
            <div className="min-w-0 flex-1">
              <div className="flex items-center gap-1 font-semibold text-amber-300">
                <Clock className="h-3.5 w-3.5 shrink-0" />
                排隊待{' '}
                {marketSession?.next_rth_exec_tw || (isTw ? '次一交易日 08:30' : '下次美股開盤')}{' '}
                {isTw ? '起掛 ROD' : '開盤補償送單'}
              </div>
              <div className="mt-0.5 text-[10px] leading-relaxed text-[#848E9C]">
                {forceQueueOffHours
                  ? `${isTw ? '非交易時段自動預約' : '非正規盤自動預約'}：${isTw ? `台股 ${queuedExecution('TW', { isPaper })}` : '美股開盤緩衝後送出限價單'}（買進上限 +${maxBuyGapChasePct}%、賣出底線 -${maxSellGapDropPct}%；跳空時掛在上限／底價等回落或反彈，絕不撤單）`
                  : `勾選測試自組 ETF 開盤補償佇列（買進上限 +${maxBuyGapChasePct}%／賣出底線 -${maxSellGapDropPct}%，跳空不撤單）；未勾選於紙上模擬立即成交`}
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

        {/* Active Off-Hours Queued Compensation Orders for this ETF */}
        {etfComps.length > 0 && (
          <div className="rounded-lg border border-amber-500/35 bg-[#19150E] p-3 text-xs">
            <div className="flex items-center justify-between gap-2">
              <span className="flex items-center gap-1.5 font-bold text-amber-300">
                <Clock className="h-3.5 w-3.5" />
                預約開盤補償單（{etfComps.length} 筆）
              </span>
              <button
                type="button"
                disabled={
                  cancellingAllComps || etfComps.every((c) => c.status === 'processing')
                }
                onClick={async () => {
                  setCancellingAllComps(true)
                  try {
                    const r = await api.cancelCustomETFCompensations(etf.id, acctId)
                    tradeIdemRef.current = null
                    await onRefresh()
                    onNotify(`已取消 $${etf.ticker} 共 ${r.cancelled} 筆預約開盤補償單`)
                  } catch (e) {
                    onNotify(`取消預約失敗：${(e as Error).message}`)
                  } finally {
                    setCancellingAllComps(false)
                  }
                }}
                className="rounded border border-amber-500/40 bg-amber-950/50 px-2 py-0.5 text-[10px] font-semibold text-amber-200 hover:bg-amber-900/60 disabled:opacity-40"
              >
                {cancellingAllComps ? '取消中...' : '全部取消'}
              </button>
            </div>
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
                  </div>
                  {c.status === 'queued' && (
                    <button
                      type="button"
                      disabled={cancellingCompId === c.id}
                      onClick={async () => {
                        setCancellingCompId(c.id)
                        try {
                          await api.cancelCompensation(c.id, acctId)
                          tradeIdemRef.current = null
                          await onRefresh()
                          onNotify(`已取消 ${c.symbol} 預約開盤補償單`)
                        } catch (e) {
                          onNotify(`取消失敗：${(e as Error).message}`)
                        } finally {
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
        {lastReceipt && lastReceipt.etf_id === etf.id && (
          <div
            className={`rounded-lg border p-2.5 text-[11px] ${
              lastReceipt.unknown_count > 0 ||
              lastReceipt.unknown ||
              lastReceipt.aborted_reason ||
              lastReceipt.skipped_count > 0
                ? 'border-amber-500/45 bg-amber-950/30 text-amber-200'
                : lastReceipt.queued
                ? 'border-amber-500/35 bg-[#17140E] text-amber-100'
                : 'border-[#00B578]/35 bg-[#0E1E18] text-[#C8F2E2]'
            }`}
          >
            <div className="flex items-center justify-between gap-2 font-bold">
              <span className="inline-flex items-center gap-1">
                {lastReceipt.unknown_count > 0 ||
                lastReceipt.unknown ||
                lastReceipt.aborted_reason ||
                lastReceipt.skipped_count > 0 ? (
                  <AlertTriangle className="h-3.5 w-3.5 text-amber-400" />
                ) : lastReceipt.queued ? (
                  <Clock className="h-3.5 w-3.5 text-amber-400" />
                ) : (
                  <CheckCircle2 className="h-3.5 w-3.5 text-[#00B578]" />
                )}
                {lastReceipt.queued
                  ? `已預約 ${lastReceipt.queued_count ?? lastReceipt.legs.length} 檔開盤補償`
                  : `成交 ${lastReceipt.filled_count}｜送出 ${lastReceipt.submitted_count}｜拒單 ${lastReceipt.rejected_count}`}
                {lastReceipt.idempotent_replay && (
                  <span className="rounded bg-sky-500/20 px-1.5 py-0.5 text-[9px] text-sky-300">
                    重送回放
                  </span>
                )}
              </span>
              <button
                type="button"
                onClick={() => setLastReceipt(null)}
                className="text-[#848E9C] hover:text-white"
              >
                <X className="h-3 w-3" />
              </button>
            </div>
            {lastReceipt.message && (
              <div className="mt-1 text-[10px] opacity-90">{lastReceipt.message}</div>
            )}
            {lastReceipt.legs.length > 0 && (
              <div className="mt-1.5 max-h-32 space-y-1 overflow-y-auto">
                {lastReceipt.legs.map((lg, i) => (
                  <div
                    key={`${lg.symbol}-${i}`}
                    className="flex items-center justify-between gap-2 rounded bg-[#15171C] px-2 py-1 font-mono-num text-[10px]"
                  >
                    <span className="text-white">
                      {lg.symbol} {lg.action === 'BUY' ? '買' : '賣'} {lg.quantity}股 @{' '}
                      {fmtPrice(lg.fill_price ?? lg.limit_price, ccy)}
                    </span>
                    <span className="rounded bg-[#22252C] px-1.5 py-0.5 text-[9px] text-[#B7BDC6]">
                      {lg.status === 'filled'
                        ? '已成交'
                        : lg.status === 'queued'
                        ? '已預約開盤'
                        : lg.status === 'submitted'
                        ? '已送出'
                        : lg.status === 'rejected'
                        ? '拒單'
                        : lg.status}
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
          brokerCash={
            dashboard.reconciliation?.cash?.effective_broker_cash_usd ??
            dashboard.reconciliation?.cash?.broker_total_cash_usd ??
            null
          }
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
            await onRefresh()
            onNotify(res.message)
          }}
        />
      )}
    </div>
  )
}
