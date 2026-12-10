import { useEffect, useMemo, useRef, useState } from 'react'
import { AlertTriangle, CheckCircle2, Save, Sliders, X } from 'lucide-react'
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
  BotItem,
  BrokerType,
  ClassicGridEditPayload,
  ClassicGridEditPreviewResult,
  ClassicGridMode,
} from '../types'
import {
  accountCurrency,
  fmtMoney,
  fmtPrice,
  fmtSignedMoney,
  isLiveAccount,
  isPaperAccount,
  isTwAccount,
} from '../utils/format'
import { accountShortLabel, orderCheckPlace } from '../utils/marketCopy'
import { useAppDialog } from './AppDialogProvider'
import type { ClassicGridChartOverlay } from './GridChart'

function parseSlippageInput(raw: string, fallback: number): number | null {
  const trimmed = raw.trim()
  if (!trimmed) return fallback
  const v = Number(trimmed)
  return Number.isFinite(v) && v >= 0 && v <= 10 ? v : null
}

function parseOptionalPrice(raw: string): { valid: boolean; value: number | null } {
  const trimmed = raw.trim()
  if (!trimmed) return { valid: true, value: null }
  const v = Number(trimmed)
  if (!Number.isFinite(v) || v <= 0) return { valid: false, value: null }
  return { valid: true, value: v }
}

interface ClassicGridEditPanelProps {
  bot: BotItem
  accountId: BrokerType
  onPreviewOverlay: (overlay: ClassicGridChartOverlay | null) => void
  onBusyChange?: (busy: boolean) => void
  onRefreshBot?: () => Promise<void>
  onCancel: () => void
  onSaved: (msg: string) => Promise<void>
  onNotify: (msg: string) => void
}

export function ClassicGridEditPanel({
  bot,
  accountId,
  onPreviewOverlay,
  onBusyChange,
  onRefreshBot,
  onCancel,
  onSaved,
  onNotify,
}: ClassicGridEditPanelProps) {
  const cg = bot.classic_grid!
  const dialog = useAppDialog()
  const ccy = accountCurrency(accountId)
  const isTw = isTwAccount(accountId)
  const isPaper = isPaperAccount(accountId)

  // Tier A: Control / Risk parameters
  const [nameStr, setNameStr] = useState(bot.name)
  const [tpStr, setTpStr] = useState(cg.take_profit_price ? String(cg.take_profit_price) : '')
  const [slStr, setSlStr] = useState(cg.stop_loss_price ? String(cg.stop_loss_price) : '')
  const [trigStr, setTrigStr] = useState(cg.trigger_price ? String(cg.trigger_price) : '')
  const [slipStr, setSlipStr] = useState(String(bot.slippage_limit_pct ?? 0.3))
  const [trailingUp, setTrailingUp] = useState(Boolean(cg.trailing_up_enabled))
  const [trailingCapStr, setTrailingCapStr] = useState(
    cg.trailing_up_cap_price ? String(cg.trailing_up_cap_price) : ''
  )

  // Tier B: Structural parameters + baseline snapshot for P1-3 dirty tracking (strict backend omit contract)
  const [structBase, setStructBase] = useState(() => ({
    lower: cg.lower_price,
    upper: cg.upper_price,
    gridCount: cg.grid_count,
    gridMode: cg.grid_mode,
    budget: bot.budget_usd,
    trailingCount: cg.trailing_up_count ?? 0,
  }))
  const [lowerStr, setLowerStr] = useState(String(cg.lower_price))
  const [upperStr, setUpperStr] = useState(String(cg.upper_price))
  const [gridCountStr, setGridCountStr] = useState(String(cg.grid_count))
  const [gridMode, setGridMode] = useState<ClassicGridMode>(cg.grid_mode)
  const [budgetStr, setBudgetStr] = useState(String(bot.budget_usd))
  const [topUpInitialBuy, setTopUpInitialBuy] = useState(false)
  const [bgSyncNote, setBgSyncNote] = useState<string | null>(null)
  const [bgStructConflict, setBgStructConflict] = useState<string | null>(null)

  const structDirty =
    lowerStr !== String(structBase.lower) ||
    upperStr !== String(structBase.upper) ||
    gridCountStr !== String(structBase.gridCount) ||
    gridMode !== structBase.gridMode ||
    budgetStr !== String(structBase.budget) ||
    topUpInitialBuy

  const applyLatestBgStruct = () => {
    setStructBase({
      lower: cg.lower_price,
      upper: cg.upper_price,
      gridCount: cg.grid_count,
      gridMode: cg.grid_mode,
      budget: bot.budget_usd,
      trailingCount: cg.trailing_up_count ?? 0,
    })
    setLowerStr(String(cg.lower_price))
    setUpperStr(String(cg.upper_price))
    setGridCountStr(String(cg.grid_count))
    setGridMode(cg.grid_mode)
    setBudgetStr(String(bot.budget_usd))
    setTopUpInitialBuy(false)
    setBgStructConflict(null)
    setBgSyncNote(null)
  }

  // P1-3: detect background range drift (e.g. intraday trailing_up) while edit panel is open!
  useEffect(() => {
    const changed =
      cg.lower_price !== structBase.lower ||
      cg.upper_price !== structBase.upper ||
      cg.grid_count !== structBase.gridCount ||
      cg.grid_mode !== structBase.gridMode ||
      bot.budget_usd !== structBase.budget ||
      (cg.trailing_up_count ?? 0) !== structBase.trailingCount
    if (!changed) return
    if (!structDirty) {
      setStructBase({
        lower: cg.lower_price,
        upper: cg.upper_price,
        gridCount: cg.grid_count,
        gridMode: cg.grid_mode,
        budget: bot.budget_usd,
        trailingCount: cg.trailing_up_count ?? 0,
      })
      setLowerStr(String(cg.lower_price))
      setUpperStr(String(cg.upper_price))
      setGridCountStr(String(cg.grid_count))
      setGridMode(cg.grid_mode)
      setBudgetStr(String(bot.budget_usd))
      setBgStructConflict(null)
      setBgSyncNote(
        `背景移動網格／參數已更新為 ${fmtPrice(cg.lower_price, ccy)} ~ ${fmtPrice(
          cg.upper_price,
          ccy
        )}（${cg.grid_count} 格），已自動同步最新區間，您的風控調整仍可不撤單直接套用。`
      )
    } else {
      setBgStructConflict(
        `編輯期間背景區間已變動為 ${fmtPrice(cg.lower_price, ccy)} ~ ${fmtPrice(
          cg.upper_price,
          ccy
        )}（原 ${fmtPrice(structBase.lower, ccy)} ~ ${fmtPrice(
          structBase.upper,
          ccy
        )}），為免覆蓋已上移之新區間，請先點擊「載入最新背景區間」後再重新確認修改。`
      )
    }
  }, [
    cg.lower_price,
    cg.upper_price,
    cg.grid_count,
    cg.grid_mode,
    cg.trailing_up_count,
    bot.budget_usd,
    structBase,
    structDirty,
    ccy,
  ])

  const [preview, setPreview] = useState<ClassicGridEditPreviewResult | null>(null)
  const [previewSig, setPreviewSig] = useState('')
  const [previewErr, setPreviewErr] = useState('')
  const [pendingCancelBanner, setPendingCancelBanner] = useState<string | null>(
    bot.pause_reason === 'classic_grid_edit_wait_cancel'
      ? '本機器人正在等待舊掛單撤銷確認，待撤單完成後按「套用並恢復」即可切換至新網格。'
      : null
  )
  const [submitting, setSubmitting] = useState(false)
  const inFlightRef = useRef(false)
  const mountedRef = useRef(true)
  const submitAbortRef = useRef<AbortController | null>(null)
  const [refreshPollTick, setRefreshPollTick] = useState(0)

  useEffect(() => {
    mountedRef.current = true
    return () => {
      mountedRef.current = false
      submitAbortRef.current?.abort()
    }
  }, [])

  useEffect(() => {
    onBusyChange?.(submitting)
    return () => onBusyChange?.(false)
  }, [submitting, onBusyChange])

  // P2-02: While waiting on live async cancel (Phase 1), poll bot/preview every 2.5s so "套用並恢復" unlocks automatically!
  useEffect(() => {
    if (!pendingCancelBanner) return
    const timer = setInterval(() => {
      setRefreshPollTick((t) => t + 1)
      void onRefreshBot?.()
    }, 2500)
    return () => clearInterval(timer)
  }, [pendingCancelBanner, onRefreshBot])

  const parsedSlip = parseSlippageInput(slipStr, bot.slippage_limit_pct ?? 0.3)
  const parsedTp = parseOptionalPrice(tpStr)
  const parsedSl = parseOptionalPrice(slStr)
  const parsedTrig = parseOptionalPrice(trigStr)
  const parsedTrailingCap = parseOptionalPrice(trailingCapStr)

  const payloadBuilt = useMemo<{ payload: ClassicGridEditPayload | null; err: string }>(() => {
    if (parsedSlip === null) {
      return { payload: null, err: '滑價保護上限必須介於 0% ~ 10%' }
    }
    if (!parsedTp.valid) return { payload: null, err: '自動止盈價格式無效' }
    if (!parsedSl.valid) return { payload: null, err: '自動止損價格式無效' }
    if (!cg.trigger_activated && !parsedTrig.valid) return { payload: null, err: '觸發價格格式無效' }
    if (trailingUp && !parsedTrailingCap.valid) return { payload: null, err: '停止上移上限價格式無效' }

    // P1-3: strictly obey backend omit contract — omit structural fields when untouched (pure Tier A edit)!
    const p: ClassicGridEditPayload = {
      name: nameStr.trim() || bot.name,
      take_profit_price: parsedTp.value,
      stop_loss_price: parsedSl.value,
      slippage_limit_pct: parsedSlip,
      trailing_up_enabled: trailingUp,
      trailing_up_cap_price: trailingUp ? parsedTrailingCap.value : null,
      ...(cg.trigger_activated ? {} : { trigger_price: parsedTrig.value }),
      ...(isPaper && bot.current_price && bot.current_price > 0
        ? { current_price: bot.current_price }
        : {}),
    }
    if (structDirty) {
      const lo = Number(lowerStr)
      const hi = Number(upperStr)
      const n = Math.floor(Number(gridCountStr))
      const bud = Number(budgetStr)
      if (!Number.isFinite(lo) || !Number.isFinite(hi) || lo <= 0 || hi <= lo) {
        return { payload: null, err: '最高價必須嚴格大於最低價且皆大於 0' }
      }
      if (!Number.isFinite(n) || n < 2 || n > 60) {
        return { payload: null, err: '網格數量必須介於 2 ~ 60 格之間' }
      }
      if (!Number.isFinite(bud) || bud <= 0) {
        return { payload: null, err: '總投資額必須大於 0' }
      }
      p.lower_price = lo
      p.upper_price = hi
      p.grid_count = n
      p.grid_mode = gridMode
      p.budget_usd = bud
      p.top_up_initial_buy = topUpInitialBuy
    }
    return { payload: p, err: '' }
  }, [
    nameStr,
    bot.name,
    bot.current_price,
    structDirty,
    lowerStr,
    upperStr,
    gridCountStr,
    gridMode,
    budgetStr,
    topUpInitialBuy,
    parsedTp.valid,
    parsedTp.value,
    parsedSl.valid,
    parsedSl.value,
    parsedTrig.valid,
    parsedTrig.value,
    parsedSlip,
    trailingUp,
    parsedTrailingCap.valid,
    parsedTrailingCap.value,
    cg.trigger_activated,
    isPaper,
  ])

  const currentSig = useMemo(
    () =>
      payloadBuilt.payload
        ? JSON.stringify([
            accountId,
            bot.id,
            bot.total_shares,
            bot.total_cost_basis,
            cg.lower_price,
            cg.upper_price,
            cg.grid_count,
            cg.per_grid_shares,
            cg.trailing_up_count ?? 0,
            refreshPollTick,
            payloadBuilt.payload,
          ])
        : '',
    [
      accountId,
      bot.id,
      bot.total_shares,
      bot.total_cost_basis,
      cg.lower_price,
      cg.upper_price,
      cg.grid_count,
      cg.per_grid_shares,
      cg.trailing_up_count,
      refreshPollTick,
      payloadBuilt.payload,
    ]
  )

  // Live debounced server-side fixed-point preview
  useEffect(() => {
    if (!payloadBuilt.payload) {
      setPreview(null)
      setPreviewSig('')
      setPreviewErr(payloadBuilt.err)
      onPreviewOverlay(null)
      return
    }
    const reqSig = currentSig
    const reqPayload = payloadBuilt.payload
    let cancelled = false
    const timer = setTimeout(() => {
      api
        .previewEditClassicGrid(bot.id, reqPayload, accountId)
        .then((res) => {
          if (cancelled) return
          setPreview(res)
          setPreviewSig(reqSig)
          setPreviewErr('')
        })
        .catch((err: unknown) => {
          if (cancelled) return
          setPreview(null)
          setPreviewSig('')
          setPreviewErr(err instanceof Error ? err.message : '試算失敗')
        })
    }, 220)
    return () => {
      cancelled = true
      clearTimeout(timer)
    }
  }, [bot.id, accountId, payloadBuilt.payload, payloadBuilt.err, currentSig, onPreviewOverlay])

  // Overlay preview lines directly onto BotDetailModal's K-line chart while editing
  useEffect(() => {
    if (!preview || preview.grid_prices.length < 2) {
      onPreviewOverlay(null)
      return
    }
    onPreviewOverlay({
      gridPrices: preview.grid_prices,
      currentPrice: bot.current_price ?? preview.reference_price,
      perGridShares: preview.new_per_grid_shares,
      initialBuyEnabled: topUpInitialBuy || bot.total_shares > 0,
      isPreview: true,
      takeProfit: parsedTp.value,
      stopLoss: parsedSl.value,
      triggerPrice: cg.trigger_activated ? (cg.trigger_price ?? null) : parsedTrig.value,
    })
  }, [
    preview,
    bot.current_price,
    parsedTp.value,
    parsedSl.value,
    parsedTrig.value,
    cg.trigger_activated,
    cg.trigger_price,
    onPreviewOverlay,
  ])

  useEffect(() => {
    return () => {
      onPreviewOverlay(null)
    }
  }, [onPreviewOverlay])

  const previewFresh = Boolean(preview && previewSig === currentSig && !previewErr)
  const canSubmit =
    !submitting && !cg.exit_active && !bgStructConflict && previewFresh && Boolean(preview?.can_apply)

  const handleSave = async () => {
    if (submitting || inFlightRef.current || !canSubmit || !payloadBuilt.payload) return
    inFlightRef.current = true
    setSubmitting(true)
    try {
      await _handleSaveInner(payloadBuilt.payload)
    } finally {
      inFlightRef.current = false
      if (mountedRef.current) setSubmitting(false)
    }
  }

  const _handleSaveInner = async (draft: ClassicGridEditPayload) => {
    const isStillValidContext = () => {
      if (!mountedRef.current) return false
      const sel = getSelectedAccountId()
      return !sel || sel === accountId
    }
    // P1-4: Warn before structural/activation edit if an unresolved unknown order exists for this symbol!
    const unresolvedSameSym = getUnresolvedUnknownOrders().filter(
      (u) => u.accountId === accountId && u.summary.includes(bot.symbol)
    )
    if (unresolvedSameSym.length > 0) {
      const proceed = await dialog.confirm({
        title: '⚠️ 防重複送出警示',
        message: `標的 ${bot.symbol} 目前尚有 ${unresolvedSameSym.length} 筆「結果不明」之委託／修改未核對：\n${unresolvedSameSym
          .map((u) => `• ${u.summary}`)
          .join('\n')}\n\n請先至${orderCheckPlace(accountId)}確認委託狀態。確定仍要套用修改？`,
        confirmText: '確認仍要送出',
        tone: 'danger',
      })
      if (!proceed || !isStillValidContext()) return
    }
    // On non-paper accounts, ALWAYS pull fresh server preview without client price hint and confirm structural edits!
    const submitPayload: ClassicGridEditPayload = isPaper
      ? draft
      : { ...draft, current_price: undefined }

    let activePreview = preview
    if (!isPaper) {
      submitAbortRef.current?.abort()
      const ctrl = new AbortController()
      submitAbortRef.current = ctrl
      try {
        activePreview = await api.previewEditClassicGrid(bot.id, submitPayload, accountId, ctrl.signal)
        if (!isStillValidContext()) return
        setPreview(activePreview)
        setPreviewSig(currentSig)
        setPreviewErr('')
      } catch (e) {
        if (!isStillValidContext() || ctrl.signal.aborted) return
        onNotify(`無法取得最新試算，尚未套用修改：${(e as Error).message}`)
        return
      }
      if (!activePreview.can_apply) {
        onNotify(activePreview.warnings[0] || '最新試算不符合修改條件，請調整參數')
        return
      }
      if (activePreview.is_structural || activePreview.will_immediately_activate) {
        const modeLbl = isLiveAccount(accountId)
          ? isTw
            ? '【🔴 永豐台股實盤 LIVE】'
            : '【🔴 永豐美股實盤 LIVE】'
          : `【${accountShortLabel(accountId)}】`
        const activateLine = activePreview.will_immediately_activate
          ? `\n⚠️ 清除觸發價將立即啟動機器人${
              (activePreview.activate_buy_shares ?? 0) > 0
                ? `並買進開單底倉約 ${(activePreview.activate_buy_shares ?? 0).toLocaleString()} 股（約 ${fmtMoney(activePreview.activate_buy_cost_usd ?? 0, ccy)}）`
                : '並開始掛出網格委託'
            }`
          : ''
        const topUpLine =
          activePreview.is_structural
            ? submitPayload.top_up_initial_buy && activePreview.top_up_shares > 0
              ? `\n自動補買底倉：約 ${activePreview.top_up_shares.toLocaleString()} 股（約 ${fmtMoney(activePreview.top_up_cost_usd, ccy)}）`
              : '\n既有持股：保留現有持股重掛上方賣單（不額外市價買賣）'
            : ''
        const oldLo = activePreview.old_lower_price ?? cg.lower_price
        const oldHi = activePreview.old_upper_price ?? cg.upper_price
        const oldCnt = activePreview.old_grid_count ?? cg.grid_count
        const ok = await dialog.confirm({
          title: `${modeLbl} ${
            activePreview.is_structural ? '確認修改普通網格結構參數' : '確認解除觸發價並立即啟動普通網格'
          }`,
          message: `機器人：${bot.name}（${bot.symbol}）\n區間：${fmtPrice(oldLo, ccy)} ~ ${fmtPrice(oldHi, ccy)}（${oldCnt} 格） → ${fmtPrice(activePreview.lower_price, ccy)} ~ ${fmtPrice(activePreview.upper_price, ccy)}（${activePreview.grid_count} 格 · ${
            activePreview.grid_mode === 'geometric' ? '等比' : '等差'
          }）\n每格股數：${activePreview.old_per_grid_shares.toLocaleString()} → ${activePreview.new_per_grid_shares.toLocaleString()} 股\n總投資額：${fmtMoney(activePreview.old_budget_usd, ccy)} → ${fmtMoney(activePreview.new_budget_usd, ccy)}（${fmtSignedMoney(activePreview.budget_delta_usd, ccy)}）\n將撤銷舊掛單：${activePreview.open_orders_to_cancel} 筆${topUpLine}${activateLine}\n\n確定套用並依新設定運作？`,
          confirmText:
            bot.pause_reason === 'classic_grid_edit_wait_cancel'
              ? '確認套用並恢復'
              : activePreview.will_immediately_activate && !activePreview.is_structural
              ? '確認立即啟動'
              : '確認修改並重掛',
          tone: isLiveAccount(accountId) ? 'danger' : 'warning',
        })
        if (!ok || !isStillValidContext()) return
      }
    }
    if (!isStillValidContext()) return

    const reqSig = JSON.stringify(['classic_grid_edit', accountId, bot.id, submitPayload])
    const summaryLabel = `修改 ${bot.symbol} 普通網格參數`
    const idemKey = getOrCreatePendingOrderKey('bot', accountId, reqSig, 'cge', summaryLabel)

    try {
      const res = await api.editClassicGrid(bot.id, submitPayload, idemKey, accountId)
      if (res.pending_cancel) {
        // Phase 1 live async cancel succeeded -> clear persistent key so Phase 2 click uses a fresh key!
        clearPendingOrderKey('bot', accountId, reqSig)
        if (mountedRef.current) {
          setPendingCancelBanner(
            res.message ||
              `已暫停並送出 ${res.pending_cancel_count ?? 1} 筆舊單撤銷，待券商確認撤單完成後再按一次「套用並恢復」。`
          )
        }
        onNotify(res.message || '已送出舊網格撤單，待撤單確認完成後再點一次套用即可切換至新網格')
        await onSaved('')
      } else if (res.unknown || res.initial_order_unknown) {
        // P1-4: Retain idempotency key & surface persistent unknown-order banner when post-edit submit timed out!
        markPendingOrderUnknown(
          'bot',
          accountId,
          reqSig,
          summaryLabel,
          res.message || '修改普通網格後啟動／補買委託結果不明（券商回應逾時）',
          idemKey
        )
        if (mountedRef.current) setPendingCancelBanner(null)
        await onSaved(
          res.message || `⚠️ 已套用參數，但啟動／補買委託結果不明，請先至${orderCheckPlace(accountId)}核對，切勿重複送出`
        )
      } else {
        clearPendingOrderKey('bot', accountId, reqSig)
        if (mountedRef.current) setPendingCancelBanner(null)
        await onSaved(
          activePreview?.is_structural
            ? `已更新 ${bot.symbol} 普通網格參數並重新配置格位`
            : activePreview?.will_immediately_activate
            ? `已解除 ${bot.symbol} 觸發價並立即啟動普通網格`
            : `已更新 ${bot.symbol} 普通網格風控／控制參數`
        )
      }
    } catch (e) {
      if (isDefiniteRejectionError(e)) {
        clearPendingOrderKey('bot', accountId, reqSig)
        onNotify(`修改參數失敗：${(e as Error).message}`)
      } else {
        // P2-10: Persist unknown outcome in sessionStorage so global banner warns across modal close/reload!
        markPendingOrderUnknown('bot', accountId, reqSig, summaryLabel, (e as Error).message, idemKey)
        onNotify(
          isAmbiguousOrderError(e)
            ? `⚠️ ${(e as Error).message}`
            : `⚠️ 修改結果不明（${(e as Error).message}），請先至${orderCheckPlace(accountId)}核對後再重試`
        )
      }
    }
  }

  return (
    <div
      data-testid="classic-grid-edit-panel"
      className="rounded-2xl border border-amber-500/40 bg-[#0B0E14] p-4 text-xs"
    >
      <div className="mb-3 flex flex-wrap items-center justify-between gap-2">
        <div className="flex items-center gap-2">
          <Sliders className="h-4 w-4 text-amber-400" />
          <span className="font-bold text-amber-300">修改普通網格參數（即時預覽）</span>
          {preview && (
            <span
              className={`rounded px-1.5 py-0.5 text-[10px] font-semibold ${
                preview.will_immediately_activate
                  ? 'bg-rose-500/20 text-rose-300'
                  : preview.is_structural
                  ? 'bg-amber-500/20 text-amber-300'
                  : 'bg-emerald-500/20 text-emerald-300'
              }`}
            >
              {preview.will_immediately_activate
                ? '⚠️ 將立即觸發啟動並送出掛單／底倉'
                : preview.is_structural
                ? '結構調整（將撤舊重掛）'
                : '僅風控／控制調整（不撤舊單）'}
            </span>
          )}
        </div>
        <div className="flex items-center gap-2">
          <button
            type="button"
            disabled={submitting}
            onClick={onCancel}
            className="inline-flex items-center gap-1 rounded-lg border border-slate-700 px-2.5 py-1 text-xs text-slate-300 hover:bg-slate-800 disabled:opacity-40"
          >
            <X className="h-3.5 w-3.5" /> 取消
          </button>
          <button
            type="button"
            data-testid="classic-grid-edit-save-btn"
            disabled={!canSubmit}
            onClick={handleSave}
            className="inline-flex items-center gap-1 rounded-lg bg-amber-500 px-3 py-1 text-xs font-bold text-slate-950 hover:bg-amber-400 disabled:cursor-not-allowed disabled:opacity-40"
          >
            <Save className="h-3.5 w-3.5" />
            {submitting
              ? '套用中…'
              : bot.pause_reason === 'classic_grid_edit_wait_cancel' || pendingCancelBanner
              ? '套用並恢復'
              : '儲存套用'}
          </button>
        </div>
      </div>

      {bgSyncNote && !bgStructConflict && (
        <div className="mb-3 flex items-start gap-2 rounded-xl border border-sky-500/40 bg-sky-500/10 p-2.5 text-[11px] text-sky-200">
          <AlertTriangle className="mt-0.5 h-4 w-4 shrink-0 text-sky-400" />
          <span>{bgSyncNote}</span>
        </div>
      )}

      {bgStructConflict && (
        <div className="mb-3 flex flex-wrap items-center justify-between gap-2 rounded-xl border border-rose-500/50 bg-rose-500/15 p-2.5 text-[11px] text-rose-200">
          <div className="flex items-start gap-2">
            <AlertTriangle className="mt-0.5 h-4 w-4 shrink-0 text-rose-400" />
            <span>{bgStructConflict}</span>
          </div>
          <button
            type="button"
            onClick={applyLatestBgStruct}
            className="rounded-lg bg-rose-500 px-2.5 py-1 text-[11px] font-bold text-white hover:bg-rose-400"
          >
            載入最新背景區間
          </button>
        </div>
      )}

      {pendingCancelBanner && (
        <div className="mb-3 flex items-start gap-2 rounded-xl border border-amber-500/40 bg-amber-500/12 p-2.5 text-[11px] text-amber-200">
          <AlertTriangle className="mt-0.5 h-4 w-4 shrink-0 text-amber-400" />
          <span>{pendingCancelBanner}</span>
        </div>
      )}

      {/* Section B: Structural Parameters */}
      <div className="rounded-xl border border-slate-800 bg-[#111622] p-3">
        <div className="mb-2 flex flex-wrap items-center justify-between gap-2">
          <span className="font-semibold text-white">1. 價格區間、格數與投資額（結構參數）</span>
          <span className="font-mono-num text-[10px] text-slate-400">
            目前持倉 {bot.total_shares.toLocaleString()} 股 · 成本下限{' '}
            {fmtMoney(bot.total_cost_basis, ccy)}
          </span>
        </div>

        <div className="grid grid-cols-2 gap-2.5 sm:grid-cols-5">
          <label className="text-[11px]">
            <span className="text-slate-400">最低價 ({ccy})</span>
            <input
              type="number"
              step="any"
              data-testid="cg-edit-lower"
              value={lowerStr}
              onChange={(e) => setLowerStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white"
            />
          </label>
          <label className="text-[11px]">
            <span className="text-slate-400">最高價 ({ccy})</span>
            <input
              type="number"
              step="any"
              data-testid="cg-edit-upper"
              value={upperStr}
              onChange={(e) => setUpperStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white"
            />
          </label>
          <label className="text-[11px]">
            <span className="text-slate-400">網格數量 (2–60)</span>
            <input
              type="number"
              min={2}
              max={60}
              step={1}
              data-testid="cg-edit-count"
              value={gridCountStr}
              onChange={(e) => setGridCountStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white"
            />
          </label>
          <div className="text-[11px]">
            <span className="text-slate-400">掛單模式</span>
            <div className="mt-1 grid grid-cols-2 gap-1">
              {(
                [
                  ['arithmetic', '等差'],
                  ['geometric', '等比'],
                ] as const
              ).map(([m, lbl]) => (
                <button
                  key={m}
                  type="button"
                  onClick={() => setGridMode(m)}
                  className={`rounded-lg py-1.5 text-center font-semibold transition ${
                    gridMode === m
                      ? 'bg-[#F96A24] text-slate-950'
                      : 'border border-slate-700 bg-[#0B0E14] text-slate-300 hover:border-slate-500'
                  }`}
                >
                  {lbl}
                </button>
              ))}
            </div>
          </div>
          <label className="col-span-2 text-[11px] sm:col-span-1">
            <span className="text-slate-400">總投資額 ({ccy})</span>
            <input
              type="number"
              step="any"
              data-testid="cg-edit-budget"
              value={budgetStr}
              onChange={(e) => setBudgetStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white"
            />
          </label>
        </div>

        {/* Option A checkbox: default off (preserve existing shares, no auto market buy/sell) */}
        <label className="mt-2.5 flex cursor-pointer items-start gap-2 rounded-lg border border-slate-800 bg-[#0B0E14] px-2.5 py-2 text-[11px] text-slate-300">
          <input
            type="checkbox"
            data-testid="cg-edit-topup"
            checked={topUpInitialBuy}
            onChange={(e) => setTopUpInitialBuy(e.target.checked)}
            className="mt-0.5 accent-[#F96A24]"
          />
          <span>
            <strong className="text-white">自動補買差額底倉</strong>（選配，預設關閉：保留既有{' '}
            {bot.total_shares.toLocaleString()} 股直接重掛上方賣單、不額外市價買賣；勾選後若新上方賣格股數不足將自動補買差額）
          </span>
        </label>
      </div>

      {/* Section A: Control / Risk Parameters */}
      <div className="mt-3 rounded-xl border border-slate-800 bg-[#111622] p-3">
        <div className="mb-2 font-semibold text-white">2. 風控與控制參數（隨時可獨立微調，不撤舊掛單）</div>
        <div className="grid grid-cols-2 gap-2.5 sm:grid-cols-5">
          <label className="text-[11px]">
            <span className="text-slate-400">自動止盈價（留空清除）</span>
            <input
              type="number"
              step="any"
              placeholder="高於最高價"
              data-testid="cg-edit-tp"
              value={tpStr}
              onChange={(e) => setTpStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white"
            />
          </label>
          <label className="text-[11px]">
            <span className="text-slate-400">自動止損價（留空清除）</span>
            <input
              type="number"
              step="any"
              placeholder="低於最低價"
              data-testid="cg-edit-sl"
              value={slStr}
              onChange={(e) => setSlStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white"
            />
          </label>
          <label className="text-[11px]">
            <span className="text-slate-400">滑價保護上限 (%)</span>
            <input
              type="number"
              min={0}
              max={10}
              step="0.1"
              data-testid="cg-edit-slippage"
              value={slipStr}
              onChange={(e) => setSlipStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white"
            />
          </label>
          <label className="text-[11px]">
            <span className="text-slate-400">
              觸發價{cg.trigger_activated ? '（已啟動）' : '（留空立即啟動）'}
            </span>
            <input
              type="number"
              step="any"
              disabled={cg.trigger_activated}
              placeholder={cg.trigger_activated ? '已觸發啟動' : '選填'}
              value={trigStr}
              onChange={(e) => setTrigStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 font-mono-num text-white disabled:opacity-45"
            />
          </label>
          <label className="col-span-2 text-[11px] sm:col-span-1">
            <span className="text-slate-400">機器人名稱</span>
            <input
              type="text"
              maxLength={80}
              value={nameStr}
              onChange={(e) => setNameStr(e.target.value)}
              className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-2.5 py-1.5 text-white"
            />
          </label>
        </div>

        <div className="mt-2.5 space-y-2 rounded-lg border border-slate-800 bg-[#0B0E14] px-2.5 py-2 text-[11px]">
          <label className="inline-flex cursor-pointer items-center gap-2 text-slate-300">
            <input
              type="checkbox"
              data-testid="cg-edit-trailing-toggle"
              checked={trailingUp}
              onChange={(e) => {
                setTrailingUp(e.target.checked)
                if (!e.target.checked) setTrailingCapStr('')
              }}
              className="accent-[#F96A24]"
            />
            <span>啟用「移動網格（向上跟漲）」：盤中漲破「上限+1格」且空倉時自動撤舊買單並上移區間</span>
          </label>
          {trailingUp && (
            <div className="flex flex-wrap items-center justify-between gap-2 border-t border-slate-800/80 pt-2">
              <span className="text-[10px] text-slate-400">
                停止上移上限價（選填，留空不限；止損維持固定不跟隨）
              </span>
              <input
                type="number"
                step="any"
                placeholder="高於最高價"
                data-testid="cg-edit-trailing-cap"
                value={trailingCapStr}
                onChange={(e) => setTrailingCapStr(e.target.value)}
                className="w-36 rounded-lg border border-slate-700 bg-[#111622] px-2.5 py-1 text-right font-mono-num text-white"
              />
            </div>
          )}
        </div>
      </div>

      {/* Live Preview Diff Strip */}
      {previewErr && (
        <div className="mt-3 flex items-start gap-2 rounded-xl border border-rose-500/40 bg-rose-500/12 p-2.5 text-[11px] text-rose-200">
          <AlertTriangle className="mt-0.5 h-4 w-4 shrink-0 text-rose-400" />
          <span>{previewErr}</span>
        </div>
      )}

      {preview && !previewErr && (
        <div className="mt-3 space-y-2 rounded-xl border border-slate-800 bg-[#111622] p-3 font-mono-num text-[11px]">
          <div className="flex flex-wrap items-center justify-between gap-2">
            <span className="flex items-center gap-1.5 font-semibold text-emerald-300">
              <CheckCircle2 className="h-3.5 w-3.5" /> 修改前後預覽對比（歷史套利與均價完整保留）
            </span>
            <span className="text-slate-400">
              每格扣費淨利潤：{preview.min_profit_pct.toFixed(2)}% ~ {preview.max_profit_pct.toFixed(2)}%
            </span>
          </div>

          <div className="grid grid-cols-2 gap-2 sm:grid-cols-4">
            <div className="rounded-lg bg-[#0B0E14] px-2.5 py-1.5">
              <div className="text-[10px] text-slate-400">每格股數</div>
              <div className="font-bold text-white">
                {preview.old_per_grid_shares} →{' '}
                <span className="text-[#F96A24]">{preview.new_per_grid_shares}</span> 股
              </div>
            </div>
            <div className="rounded-lg bg-[#0B0E14] px-2.5 py-1.5">
              <div className="text-[10px] text-slate-400">總投資額變化</div>
              <div className="font-bold text-white">
                {fmtMoney(preview.new_budget_usd, ccy, 0)}{' '}
                <span className="text-[10px] text-slate-400">
                  ({fmtSignedMoney(preview.budget_delta_usd, ccy, 0)})
                </span>
              </div>
            </div>
            <div className="rounded-lg bg-[#0B0E14] px-2.5 py-1.5">
              <div className="text-[10px] text-slate-400">既有持股重映射</div>
              <div className="font-bold text-sky-300">
                {preview.existing_shares > 0
                  ? `${preview.existing_shares} 股 → 上方 ${preview.mapped_holding_grids} 格`
                  : '目前空倉'}
              </div>
            </div>
            <div className="rounded-lg bg-[#0B0E14] px-2.5 py-1.5">
              <div className="text-[10px] text-slate-400">
                {preview.top_up_shares > 0 ? '預估補買 / 撤舊單' : '待撤舊單 / 可用現金'}
              </div>
              <div className="font-bold text-white">
                {preview.top_up_shares > 0
                  ? `+${preview.top_up_shares} 股 (${fmtMoney(preview.top_up_cost_usd, ccy, 0)})`
                  : `${preview.open_orders_to_cancel} 筆 / ${fmtMoney(preview.available_cash_usd, ccy, 0)}`}
              </div>
            </div>
          </div>

          {preview.warnings.length > 0 && (
            <div className="space-y-1 rounded-lg border border-amber-500/35 bg-amber-500/10 p-2 text-[11px] text-amber-200">
              {preview.warnings.map((w, i) => (
                <div key={i} className="flex items-start gap-1.5">
                  <AlertTriangle className="mt-0.5 h-3.5 w-3.5 shrink-0 text-amber-400" />
                  <span>{w}</span>
                </div>
              ))}
            </div>
          )}
        </div>
      )}
    </div>
  )
}
