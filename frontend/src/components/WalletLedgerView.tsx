import { useEffect, useRef, useState } from 'react'
import {
  AlertTriangle,
  ArrowDownToLine,
  Banknote,
  Briefcase,
  Check,
  ClipboardList,
  Edit3,
  Eye,
  EyeOff,
  Gauge,
  Radio,
  RefreshCw,
  Save,
  Shield,
  Wallet,
  X,
} from 'lucide-react'
import { api, createIdempotencyKey, downloadLedgerCsv, isDefiniteRejectionError } from '../api'
import { useAppDialog } from './AppDialogProvider'
import { CashDeficitAckModal } from './CashDeficitAckModal'
import { orderNotice } from '../utils/orderNotice'
import { reconciliationPending, type DashboardRefresh } from '../utils/reconcileStatus'
import type { TradingFeeds } from '../utils/tradingFeeds'
import {
  brokerCashForReview,
  isTwT0UnconfirmedError,
  liveNetWorth,
  resolveVerifiedBrokerNetCash,
  shouldShowTwT0ConfirmAction,
} from '../utils/cashDisplay'
import { EtfBadge } from './EtfBasketLegs'
import { GlobalLiveBreakdown, useConfirmedLiveSwitch } from './GlobalLiveBreakdown'
import { summarizeProtectionPlan } from './PositionProtectionModal'
import type {
  BrokerType,
  ColorScheme,
  DashboardSnapshot,
  GlobalLiveSummary,
  PoolAllocation,
  PoolPatchPayload,
  PositionProtectionPlan,
  SafeWithdrawableInfo,
} from '../types'
import {
  accountCurrency,
  fmtAltMoney,
  fmtBotPrice,
  fmtBytes,
  fmtMoney,
  fmtNativeTwd,
  fmtPrice,
  fmtShortTime,
  fmtSignedMoney,
  fmtSignedPct,
  fmtTwd,
  fmtUsd,
  getMarketColors,
  isLiveAccount as checkLiveAccount,
  isSimAccount as checkSimAccount,
  isTwAccount,
} from '../utils/format'

interface WalletLedgerViewProps {
  dashboard: DashboardSnapshot
  feeds: TradingFeeds
  globalLiveSummary?: GlobalLiveSummary | null
  hideBalance?: boolean
  onToggleHideBalance?: () => void
  positionProtections?: Record<string, PositionProtectionPlan>
  colorScheme: ColorScheme
  refreshKey: number
  onPatchPools: (patch: PoolPatchPayload) => Promise<void>
  onRefresh: DashboardRefresh
  onOpenTrade: (symbol: string, mode: 'bot' | 'spot', customEtfId?: string | null) => void
  onOpenProtection?: (symbol: string) => void
  onOpenCustomETF?: () => void
  onSwitchAccount?: (accountId: BrokerType, confirmLiveSwitch?: boolean) => Promise<void>
  onNotify?: (msg: string) => void
}

export function WalletLedgerView({
  dashboard,
  feeds,
  globalLiveSummary,
  hideBalance = false,
  onToggleHideBalance,
  positionProtections = {},
  colorScheme,
  refreshKey,
  onPatchPools,
  onRefresh,
  onOpenTrade,
  onOpenProtection,
  onOpenCustomETF,
  onSwitchAccount,
  onNotify,
}: WalletLedgerViewProps) {
  const dialog = useAppDialog()
  const colors = getMarketColors(colorScheme)
  const { summary, pools, bots, broker, settings } = dashboard
  const acctId = dashboard.account?.account_id || broker.broker_type
  const isTw = isTwAccount(acctId)
  const ccy = dashboard.account?.currency || accountCurrency(acctId)
  const isSimAccount = Boolean(dashboard.account?.is_simulation || checkSimAccount(acctId))
  const isLiveAccount = Boolean(dashboard.account?.is_live || checkLiveAccount(acctId))
  const acctLabel =
    dashboard.account?.label ||
    (acctId === 'shioaji_live'
      ? '永豐美股實盤'
      : acctId === 'shioaji_sim'
      ? '永豐美股模擬'
      : acctId === 'shioaji_tw_live'
      ? '永豐台股實盤'
      : acctId === 'shioaji_tw_sim'
      ? '永豐台股模擬'
      : acctId === 'paper_tw'
      ? '台股紙上模擬'
      : acctId === 'ibkr'
      ? 'IBKR 美股'
      : '美股紙上模擬')
  const liveSummary = dashboard.global_live_summary ?? globalLiveSummary ?? null
  const currentAcctUnconfirmed =
    !isSimAccount && Boolean(summary.balance_unconfirmed || pools.balance_confirmed === false)
  const manualPositions = dashboard.manual_positions || []
  const customEtfs = dashboard.custom_etfs || []
  const heldCustomEtfs = customEtfs.filter((e) => (e.market_value_usd ?? 0) > 0)
  const fxRate = summary.usd_twd_rate || 32.5

  const [breakdownOpen, setBreakdownOpen] = useState(false)
  const confirmLiveSwitch = useConfirmedLiveSwitch(onSwitchAccount)
  const [editing, setEditing] = useState(false)
  const withdrawIdemRef = useRef<{ sig: string; key: string } | null>(null)
  const [draft, setDraft] = useState<PoolAllocation>(pools)
  const editBaselineRef = useRef<PoolAllocation | null>(null)
  const [saving, setSaving] = useState(false)
  const [confirmingBalance, setConfirmingBalance] = useState(false)
  const [syncingBankBalance, setSyncingBankBalance] = useState(false)
  const withdrawInFlightRef = useRef(false)

  const reconCash = dashboard.reconciliation?.cash
  const pending = isLiveAccount && reconciliationPending(dashboard.reconciliation)
  const brokerBankCash = resolveVerifiedBrokerNetCash(reconCash, dashboard.reconciliation)

  const handleSyncBankBalance = async (confirmTwT0Settled = false) => {
    if (syncingBankBalance) return
    if (confirmTwT0Settled) {
      const t0Amt = reconCash?.tw_t0_pending_amount_twd
      const t0Side = reconCash?.tw_t0_pending_side
      const sideAction = t0Side === 'recv' ? '應收交割款已實際入帳' : '應付交割款已實際扣款'
      const amtLine =
        t0Amt && t0Amt > 0 ? `今日待確認交割金額：${fmtNativeTwd(t0Amt, 0)}（${t0Side === 'recv' ? '賣出應收' : '買進應付'}）\n\n` : ''
      const ok = await dialog.confirm({
        title: `確認今日台股交割${t0Side === 'recv' ? '已入帳' : '已扣款'}`,
        message: `${amtLine}系統目前無法自動區分今日交割款是否已從銀行交割戶完成交割（例如同時有其他出入金或盤後重啟）。\n\n請先打開永豐銀行／大戶投 App 確認今日${sideAction}完成，再點確認，系統將立即同步最新餘額。`,
        confirmText: `我已確認${t0Side === 'recv' ? '已入帳' : '已扣款'}，立即同步`,
        tone: 'warning',
      })
      if (!ok) return
    }
    setSyncingBankBalance(true)
    let triggerT0Prompt = false
    try {
      const res = await api.syncBrokerBalance(acctId, confirmTwT0Settled)
      await onRefresh(res.reconciliation ?? null)
      onNotify?.(res.message || '已同步永豐銀行交割戶可用現金')
    } catch (e) {
      const msg = orderNotice(e)
      await onRefresh(null).catch(() => {})
      if (!confirmTwT0Settled && isTw && isTwT0UnconfirmedError(msg)) {
        triggerT0Prompt = true
      } else if (onNotify) {
        onNotify(`同步銀行餘額失敗：${msg}`)
      } else {
        await dialog.alert({ title: '同步銀行餘額失敗', message: msg })
      }
    } finally {
      setSyncingBankBalance(false)
    }
    if (triggerT0Prompt) {
      await handleSyncBankBalance(true)
    }
  }
  const [tab, setTab] = useState<'ledger' | 'orders'>('ledger')
  const { orders, ledger } = feeds
  const [withdrawable, setWithdrawable] = useState<SafeWithdrawableInfo | null>(null)
  const [withdrawableFailed, setWithdrawableFailed] = useState(false)
  const [loadingWithdrawable, setLoadingWithdrawable] = useState(false)
  const [deficitAckOpen, setDeficitAckOpen] = useState(false)
  const withdrawableCtrlRef = useRef<AbortController | null>(null)
  const withdrawableReqSeqRef = useRef(0)
  const activeAcctRef = useRef<BrokerType>(acctId)
  const prevWithdrawableAcctRef = useRef<BrokerType>(acctId)
  const loadingWithdrawableRef = useRef(loadingWithdrawable)
  const onRefreshRef = useRef(onRefresh)
  const mountedRef = useRef(true)
  activeAcctRef.current = acctId
  onRefreshRef.current = onRefresh

  useEffect(() => {
    mountedRef.current = true
    return () => {
      mountedRef.current = false
      withdrawableCtrlRef.current?.abort()
    }
  }, [])

  useEffect(() => {
    setDeficitAckOpen(false)
  }, [acctId])

  useEffect(() => {
    let alive = true
    const reqAcct = acctId
    withdrawableCtrlRef.current?.abort()
    const ctrl = new AbortController()
    withdrawableCtrlRef.current = ctrl
    const seq = ++withdrawableReqSeqRef.current
    if (prevWithdrawableAcctRef.current !== reqAcct) {
      prevWithdrawableAcctRef.current = reqAcct
      setWithdrawable(null)
    }
    loadingWithdrawableRef.current = true
    setLoadingWithdrawable(true)
    api
      .getSafeWithdrawable(reqAcct, false, ctrl.signal)
      .then((w) => {
        if (alive && !ctrl.signal.aborted && seq === withdrawableReqSeqRef.current && activeAcctRef.current === reqAcct) {
          setWithdrawableFailed(false)
          setWithdrawable(w)
        }
      })
      .catch(() => {
        if (alive && !ctrl.signal.aborted && seq === withdrawableReqSeqRef.current && activeAcctRef.current === reqAcct) {
          setWithdrawableFailed(true)
        }
      })
      .finally(() => {
        if (alive && seq === withdrawableReqSeqRef.current && activeAcctRef.current === reqAcct) {
          loadingWithdrawableRef.current = false
          setLoadingWithdrawable(false)
        }
      })
    return () => {
      alive = false
      ctrl.abort()
    }
  }, [refreshKey, acctId])

  const needsWithdrawableReprobe = isLiveAccount && (withdrawableFailed || !withdrawable?.broker_verified)
  const showWithdrawable = !pending && !withdrawableFailed
  useEffect(() => {
    if (!needsWithdrawableReprobe) return
    let alive = true
    const reqAcct = acctId
    let probeCtrl: AbortController | null = null
    let inFlight = false
    const timer = window.setInterval(() => {
      if (!alive || inFlight || document.hidden || loadingWithdrawableRef.current || activeAcctRef.current !== reqAcct) {
        return
      }
      inFlight = true
      withdrawableCtrlRef.current?.abort()
      const ctrl = new AbortController()
      probeCtrl = ctrl
      withdrawableCtrlRef.current = ctrl
      const seq = ++withdrawableReqSeqRef.current
      api
        .getSafeWithdrawable(reqAcct, false, ctrl.signal)
        .then((w) => {
          if (!alive || ctrl.signal.aborted || seq !== withdrawableReqSeqRef.current || activeAcctRef.current !== reqAcct) {
            return
          }
          setWithdrawableFailed(false)
          setWithdrawable(w)
          if (w.broker_verified) {
            void onRefreshRef.current()
          }
        })
        .catch(() => {
          // Transient poll errors retry on the next 15s tick without clobbering UI state
        })
        .finally(() => {
          inFlight = false
          if (alive && mountedRef.current && seq === withdrawableReqSeqRef.current && activeAcctRef.current === reqAcct) {
            loadingWithdrawableRef.current = false
            setLoadingWithdrawable(false)
          }
        })
    }, 15_000)
    return () => {
      alive = false
      window.clearInterval(timer)
      probeCtrl?.abort()
    }
  }, [needsWithdrawableReprobe, acctId])

  const handleRefreshWithdrawable = async () => {
    const reqAcct = acctId
    const wasUnverified = isLiveAccount && (!withdrawable || !withdrawable.broker_verified)
    withdrawableCtrlRef.current?.abort()
    const ctrl = new AbortController()
    withdrawableCtrlRef.current = ctrl
    const seq = ++withdrawableReqSeqRef.current
    loadingWithdrawableRef.current = true
    setLoadingWithdrawable(true)
    try {
      const w = await api.getSafeWithdrawable(reqAcct, true, ctrl.signal)
      if (mountedRef.current && !ctrl.signal.aborted && seq === withdrawableReqSeqRef.current && activeAcctRef.current === reqAcct) {
        setWithdrawableFailed(false)
        setWithdrawable(w)
        if (wasUnverified && w.broker_verified) {
          void onRefreshRef.current()
        }
      }
    } catch (e) {
      if (mountedRef.current && !ctrl.signal.aborted && seq === withdrawableReqSeqRef.current && activeAcctRef.current === reqAcct) {
        setWithdrawableFailed(true)
        onNotify?.(`更新可安全轉出金額失敗：${orderNotice(e, undefined, '請稍後重新試算。')}`)
      }
    } finally {
      if (mountedRef.current && seq === withdrawableReqSeqRef.current && activeAcctRef.current === reqAcct) {
        loadingWithdrawableRef.current = false
        setLoadingWithdrawable(false)
      }
    }
  }

  const reconCashDiff =
    reconCash?.supported && reconCash.status === 'mismatch'
      ? (reconCash.adjusted_diff_usd ?? reconCash.diff_usd ?? 0)
      : 0
  const withdrawableDeficit =
    withdrawable?.broker_verified && withdrawable.cash_diff_usd != null && withdrawable.cash_diff_usd < -Math.max(settings.cash_reconcile_tolerance_usd || 1, 0.01)
      ? withdrawable.cash_diff_usd
      : 0
  const hasCashDeficit = isLiveAccount && (reconCashDiff < 0 || withdrawableDeficit < 0)
  const effectiveDeficitDiff = reconCashDiff < 0 ? reconCashDiff : withdrawableDeficit

  const openEdit = () => {
    const snap = { ...pools }
    editBaselineRef.current = snap
    setDraft(snap)
    setEditing(true)
  }

  const handleQuickConfirmBalance = async () => {
    // R3 P3-4: Never confirm an unseen balance while `hideBalance` is active!
    if (hideBalance) {
      onToggleHideBalance?.()
      return
    }
    setConfirmingBalance(true)
    try {
      const patch: PoolPatchPayload = { confirm_balance: true }
      if (pools.version !== undefined) {
        patch.expected_version = pools.version
      }
      await onPatchPools(patch)
    } finally {
      setConfirmingBalance(false)
    }
  }

  const handleSave = async () => {
    // P1-17: Diff against the snapshot captured at openEdit() and send THAT baseline version!
    const base = editBaselineRef.current || pools
    const patch: PoolPatchPayload = {}
    if (!isLiveAccount && draft.total_capital_usd !== base.total_capital_usd) {
      patch.total_capital_usd = draft.total_capital_usd
    }
    if (draft.broker_cash_usd !== base.broker_cash_usd) {
      patch.broker_cash_usd = draft.broker_cash_usd
    }
    if (draft.emergency_cash_usd !== base.emergency_cash_usd) {
      patch.emergency_cash_usd = draft.emergency_cash_usd
    }
    if (draft.sgov_parked_usd !== base.sgov_parked_usd) {
      patch.sgov_parked_usd = draft.sgov_parked_usd
    }
    if (Object.keys(patch).length === 0) {
      if (currentAcctUnconfirmed) {
        patch.confirm_balance = true
      } else {
        setEditing(false)
        return
      }
    }
    if (base.version !== undefined) {
      patch.expected_version = base.version
    }
    setSaving(true)
    try {
      await onPatchPools(patch)
      setEditing(false)
    } finally {
      setSaving(false)
    }
  }

  const totalAssets = Math.max(summary.total_net_worth_usd, 1)
  const nonCoreManualTotal = manualPositions
    .filter((m) => m.symbol !== 'TSLA' && m.symbol !== 'SPCX')
    .reduce((acc, m) => acc + (m.market_value_usd || 0), 0)
  const coreTotal = summary.core_stock_market_value_usd + nonCoreManualTotal
  const customEtfTotal = summary.custom_etfs_market_value_usd ?? 0
  const emergencyTotal = pools.emergency_cash_usd + pools.skimmed_cash_pool_usd
  const gridTotal =
    summary.wide_grid_market_value_usd + pools.broker_cash_usd + pools.sgov_parked_usd

  const corePct = Math.round((coreTotal / totalAssets) * 1000) / 10
  const customEtfPct = Math.round((customEtfTotal / totalAssets) * 1000) / 10
  const emergencyPct = Math.round((emergencyTotal / totalAssets) * 1000) / 10
  const gridPct = Math.round((gridTotal / totalAssets) * 1000) / 10
  const quotaPct = Math.min(summary.monthly_quota_pct, 100)

  const liveFxRate = liveSummary?.usd_twd_rate || fxRate
  const { usd: liveNetWorthUsd, twd: liveNetWorthTwd } = liveNetWorth(
    liveSummary, summary.total_net_worth_usd, isLiveAccount, isTw, liveFxRate
  )

  const breakdownProps = {
    summary: liveSummary,
    fxRate: liveFxRate,
    hideBalance,
    open: breakdownOpen,
    onOpenChange: setBreakdownOpen,
    currentAccountId: acctId,
    onSelectAccount: confirmLiveSwitch,
    toggleClassName: 'flex w-full items-end justify-between gap-2 text-left',
  }

  return (
    <div className="mx-auto max-w-6xl space-y-4 p-3 sm:p-5">
      {!isLiveAccount && (
        <div className="flex flex-wrap items-center justify-between gap-2 rounded-xl border border-amber-500/35 bg-amber-950/25 px-3.5 py-2.5 text-xs text-amber-200">
          <div className="flex items-center gap-2">
            <AlertTriangle className="h-4 w-4 shrink-0 text-amber-400" />
            <span>
              目前檢視【<strong className="text-white">{acctLabel}</strong>】
              {isSimAccount ? '模擬帳本' : '非實盤帳號'}：
              <strong className="text-white">「全域投資總淨值」僅統計實盤帳號，不含模擬盤</strong>
              ；下方持倉、可用現金、三資金池與明細為本帳號獨立資料。
            </span>
          </div>
          <span className="rounded bg-amber-500/20 px-2 py-0.5 font-mono-num text-[11px] font-semibold text-amber-300">
            本帳號{isSimAccount ? '模擬' : ''}淨值{' '}
            {hideBalance ? '••••' : fmtMoney(summary.total_net_worth_usd, ccy)}
          </span>
        </div>
      )}

      {/* Top 4 Asset KPI Cards */}
      <div
        className={`grid grid-cols-1 gap-3 sm:grid-cols-2 ${
          breakdownOpen ? 'lg:grid-cols-3' : 'lg:grid-cols-4'
        }`}
      >
        {/* The expanded breakdown needs the full row; the other KPI cards move below it */}
        <div
          className={`min-w-0 rounded-xl border border-[#22252C] bg-[#121316] p-4 ${
            breakdownOpen ? 'sm:col-span-full' : ''
          }`}
        >
          <div className="flex items-center justify-between gap-1 text-xs text-[#848E9C]">
            <span className="flex items-center gap-1.5">
              <Wallet className="h-3.5 w-3.5 text-[#F96A24]" /> 總資金（台股＋美股淨值）
              {onToggleHideBalance && (
                <button
                  type="button"
                  onClick={onToggleHideBalance}
                  className="rounded p-0.5 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
                  title={hideBalance ? '顯示所有資產金額' : '隱藏所有資產金額'}
                >
                  {hideBalance ? <EyeOff className="h-3.5 w-3.5" /> : <Eye className="h-3.5 w-3.5" />}
                </button>
              )}
            </span>
            <span className="rounded bg-[#00B578]/15 px-1.5 py-0.5 text-[10px] font-semibold text-[#00B578]">
              僅計實盤·不含模擬盤
            </span>
          </div>
          {liveSummary?.degraded && liveNetWorthUsd === null ? (
            <GlobalLiveBreakdown {...breakdownProps}>
              <div className="min-w-0">
                <div className="mt-1.5 font-mono-num text-xl font-bold text-amber-300">
                  實盤讀取異常
                </div>
                <div className="mt-1 break-words text-[11px] text-amber-300/90">
                  {orderNotice(liveSummary.degraded_reason, undefined, '暫時無法讀取實盤帳本，請稍後重新整理。')}
                </div>
              </div>
            </GlobalLiveBreakdown>
          ) : liveNetWorthUsd === null ? (
            <>
              <div className="mt-1.5 font-mono-num text-xl font-bold text-[#848E9C]">
                載入實盤淨值中...
              </div>
              <div className="mt-1 text-[11px] text-[#848E9C]">不含紙上模擬／永豐模擬</div>
            </>
          ) : (
            <>
              <GlobalLiveBreakdown {...breakdownProps}>
                <div className="min-w-0">
                  <div className="mt-1.5 font-mono-num text-2xl font-bold text-white">
                    {hideBalance
                      ? '••••••••'
                      : isTw && liveNetWorthTwd != null
                      ? fmtNativeTwd(liveNetWorthTwd, 0)
                      : fmtUsd(liveNetWorthUsd)}
                  </div>
                  <div className="mt-1 flex flex-wrap items-center gap-1.5 font-mono-num text-xs text-[#848E9C]">
                    <span>
                      {hideBalance
                        ? '已隱藏'
                        : isTw
                        ? `≈ ${fmtUsd(liveNetWorthUsd)}`
                        : `≈ ${
                            liveSummary?.total_net_worth_twd != null
                              ? fmtNativeTwd(liveSummary.total_net_worth_twd, 0)
                              : fmtTwd(liveNetWorthUsd, liveFxRate, 0)
                          }`}
                    </span>
                    {!hideBalance &&
                      liveSummary?.tw_live_net_worth_twd != null &&
                      liveSummary?.us_live_net_worth_usd != null && (
                        <span className="w-full text-[11px] text-[#00B578]">
                          台股 {fmtNativeTwd(liveSummary.tw_live_net_worth_twd, 0)} ＋ 美股{' '}
                          {fmtUsd(liveSummary.us_live_net_worth_usd, 0)}
                        </span>
                      )}
                    {liveSummary?.balance_unconfirmed && (
                      <span
                        className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300"
                        title="實盤帳本尚未經使用者「調整餘額」或券商餘額對帳確認"
                      >
                        餘額待確認
                      </span>
                    )}
                    {liveSummary?.valuation_uses_cost_fallback && (
                      <span className="rounded bg-amber-500/15 px-1 py-0.5 text-[10px] text-amber-300">
                        含成本估值
                      </span>
                    )}
                    {liveSummary?.valuation_stale && (
                      <span
                        className="rounded bg-amber-500/15 px-1 py-0.5 text-[10px] text-amber-300"
                        title={
                          liveSummary.valuation_as_of
                            ? `最近實盤報價時間：${liveSummary.valuation_as_of}`
                            : '部分實盤持倉報價非即時'
                        }
                      >
                        報價非即時
                      </span>
                    )}
                  </div>
                </div>
              </GlobalLiveBreakdown>
              {liveSummary?.degraded && liveSummary.degraded_reason && (
                <div className="mt-1 text-[10px] text-amber-300">
                  ⚠️ {orderNotice(liveSummary.degraded_reason, undefined, '暫時無法讀取實盤帳本，請稍後重新整理。')}
                </div>
              )}
              {isLiveAccount && currentAcctUnconfirmed && !editing && (
                <div className="mt-1.5 flex flex-wrap items-center gap-1.5">
                  {hideBalance ? (
                    <button
                      type="button"
                      disabled={!onToggleHideBalance}
                      onClick={() => onToggleHideBalance?.()}
                      className="inline-flex items-center gap-1 rounded bg-amber-500/20 px-2 py-0.5 text-[10px] font-semibold text-amber-300 hover:bg-amber-500/30 disabled:opacity-50"
                      title="請先顯示金額再確認實盤餘額，避免誤確認隱藏數值"
                    >
                      <Eye className="h-3 w-3" />
                      顯示餘額後確認
                    </button>
                  ) : (
                    <button
                      type="button"
                      disabled={confirmingBalance}
                      onClick={handleQuickConfirmBalance}
                      className="inline-flex items-center gap-1 rounded bg-[#00B578]/20 px-2 py-0.5 text-[10px] font-semibold text-[#00B578] hover:bg-[#00B578]/30 disabled:opacity-50"
                    >
                      <Check className="h-3 w-3" />
                      {confirmingBalance ? '確認中...' : '一鍵確認目前餘額'}
                    </button>
                  )}
                  <button
                    type="button"
                    onClick={openEdit}
                    className="rounded bg-amber-500/15 px-2 py-0.5 text-[10px] font-semibold text-amber-300 hover:bg-amber-500/25"
                  >
                    調整金額
                  </button>
                </div>
              )}
            </>
          )}
          {!isLiveAccount && (
            <div className="mt-1.5 border-t border-[#1F2229] pt-1.5 font-mono-num text-[10px] text-[#848E9C]">
              本{isSimAccount ? '模擬' : ''}帳號淨值{' '}
              {hideBalance ? '••••' : fmtMoney(summary.total_net_worth_usd, ccy)}（不計入全域）
            </div>
          )}
        </div>

        <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4">
          <div className="flex items-center justify-between text-xs text-[#848E9C]">
            <span className="flex items-center gap-1.5">
              <Briefcase className="h-3.5 w-3.5 text-sky-400" />{' '}
              {isSimAccount ? '模擬總持倉價值' : '當前總持倉價值'}
            </span>
            <span className={`font-mono-num text-xs font-semibold ${colors.pnlText(summary.total_unrealized_pnl_usd)}`}>
              {hideBalance ? '••••' : fmtSignedMoney(summary.total_unrealized_pnl_usd, ccy)}
            </span>
          </div>
          <div className="mt-1.5 font-mono-num text-2xl font-bold text-white">
            {hideBalance ? '••••••••' : fmtMoney(summary.total_holdings_value_usd, ccy)}
          </div>
          <div className="mt-1 font-mono-num text-[11px] text-[#848E9C]">
            {hideBalance
              ? '機器人 •••• · 自組ETF •••• · 手動 ••••'
              : `機器人 ${fmtMoney(summary.bot_holdings_value_usd, ccy, 0)} · 自組ETF ${fmtMoney(customEtfTotal, ccy, 0)} · 手動 ${fmtMoney(summary.manual_positions_market_value_usd, ccy, 0)}`}
          </div>
        </div>

        <div className={`rounded-xl border bg-[#121316] p-4 ${pending ? 'border-amber-500/45 text-amber-200' : 'border-[#00B578]/35 text-[#00B578]'}`}>
          <div className="flex items-center justify-between gap-1 text-xs">
            <span>{isSimAccount ? '模擬交割戶現金' : pending ? '本機交割戶現金（待對帳）' : '交割戶可用現金'}</span>
            {isLiveAccount ? (
              <button
                type="button"
                disabled={syncingBankBalance || Boolean(broker.degraded)}
                onClick={() => void handleSyncBankBalance(false)}
                className="inline-flex items-center gap-1 rounded bg-current/10 px-2 py-0.5 font-mono-num text-[10px] font-semibold hover:bg-current/20 disabled:opacity-50"
                title={
                  broker.degraded
                    ? '券商連線確認中（系統約 10 秒自動重對帳，期間暫停覆寫餘額）'
                    : '即時向永豐 API 讀取銀行交割戶可用現金並寫入本帳本'
                }
              >
                <RefreshCw className={`h-3 w-3 ${syncingBankBalance ? 'animate-spin' : ''}`} />
                {syncingBankBalance ? '同步中...' : broker.degraded ? '重對帳中' : '同步永豐銀行'}
              </button>
            ) : (
              <span className="font-mono-num text-[10px]">{isSimAccount ? acctLabel : '立即可下單'}</span>
            )}
          </div>
          <div className="mt-1.5 font-mono-num text-2xl font-bold">
            {hideBalance ? '••••••••' : fmtMoney(summary.available_broker_cash_usd, ccy)}
          </div>
          <div className="mt-1 font-mono-num text-[11px] text-[#848E9C]">
            {hideBalance ? '已隱藏' : `≈ ${fmtAltMoney(summary.available_broker_cash_usd, ccy, fxRate)}`}
          </div>
          {isLiveAccount && (
            <div className="mt-1.5 border-t border-[#1F2229] pt-1.5 text-[10px]">
              {broker.connected && broker.degraded && (
                <div className="mb-1 rounded bg-amber-500/12 px-2 py-1 text-amber-200">
                  ⚠️ {orderNotice(broker.message, undefined, '券商連線確認中，請稍後重新對帳。')}
                </div>
              )}
              {brokerBankCash != null ? (
                <span className="font-mono-num text-sky-300">
                  {pools.skimmed_cash_pool_usd > 0 ? '券商交割淨總額（含抽水保留）' : '券商交割淨總額'}：
                  {hideBalance ? '••••' : fmtMoney(brokerBankCash, ccy)}
                </span>
              ) : pending ? (
                <span className="text-amber-300/90">
                  券商對帳尚未完成，請重新同步並核對庫存與交割明細。
                </span>
              ) : broker.connected && !broker.degraded ? (
                <span className="text-amber-300/90">
                  尚未取得永豐銀行交割淨總額，點上方「同步永豐銀行」查詢
                </span>
              ) : !broker.connected ? (
                <span className="text-amber-300/90">
                  {orderNotice(broker.message, undefined, '尚未連線，請檢查券商設定。')}
                </span>
              ) : null}
              {shouldShowTwT0ConfirmAction(isTw, reconCash) && (
                <div className="mt-1.5 flex flex-wrap items-center justify-between gap-1.5 rounded bg-amber-500/12 px-2 py-1 text-[10px] text-amber-200">
                  <span>
                    今日交割
                    {reconCash?.tw_t0_pending_amount_twd
                      ? ` ${fmtNativeTwd(reconCash.tw_t0_pending_amount_twd, 0)}（${
                          reconCash.tw_t0_pending_side === 'recv' ? '應收' : '應付'
                        }）`
                      : ''}
                    待確認
                    {!reconCash?.tw_t0_manual_confirm_recommended && reconCash?.status !== 'mismatch'
                      ? '（通常 10:00 前自動完成，若已於網銀確認可提前同步）'
                      : ''}
                  </span>
                  <button
                    type="button"
                    disabled={syncingBankBalance}
                    onClick={() => void handleSyncBankBalance(true)}
                    className="rounded bg-amber-500/25 px-1.5 py-0.5 font-semibold text-amber-200 hover:bg-amber-500/40 disabled:opacity-50"
                  >
                    確認今日交割已完成並同步
                  </button>
                </div>
              )}
            </div>
          )}
        </div>

        <div className="rounded-xl border border-[#F96A24]/35 bg-[#121316] p-4">
          <div className="flex items-center justify-between text-xs text-[#F96A24]">
            <span className="flex items-center gap-1">
              <Banknote className="h-3.5 w-3.5" />{' '}
              {isSimAccount ? '模擬已抽水現金' : '已抽水可提領現金'}
            </span>
            {summary.total_skimmed_profit_usd > 0 ? (
              <button
                type="button"
                onClick={async () => {
                  if (withdrawInFlightRef.current) return
                  withdrawInFlightRef.current = true
                  try {
                    const raw = await dialog.prompt({
                      title: '紀錄抽水提領',
                      message: `請輸入${isSimAccount ? '要從模擬抽水池扣除' : '已從券商提領匯出'}的抽水金額 ${ccy}（上限 ${summary.total_skimmed_profit_usd.toFixed(2)}）：`,
                      defaultValue: summary.total_skimmed_profit_usd.toFixed(2),
                      inputMode: 'decimal',
                      confirmText: '確認紀錄提領',
                    })
                    if (!raw) return
                    const amt = Number(raw)
                    if (!Number.isFinite(amt) || amt <= 0) return
                    const wdSig = `${acctId}:external:${amt.toFixed(2)}`
                    if (!withdrawIdemRef.current || withdrawIdemRef.current.sig !== wdSig) {
                      withdrawIdemRef.current = { sig: wdSig, key: createIdempotencyKey('wd') }
                    }
                    const wdKey = withdrawIdemRef.current.key
                    try {
                      await api.withdrawSkimmed(amt, 'external', acctId, wdKey)
                      withdrawIdemRef.current = null
                      await onRefresh()
                    } catch (e) {
                      if (isDefiniteRejectionError(e)) {
                        withdrawIdemRef.current = null
                      }
                      await dialog.alert({
                        title: '紀錄提領失敗',
                        message: (e as Error).message,
                      })
                    }
                  } finally {
                    withdrawInFlightRef.current = false
                  }
                }}
                className="rounded bg-[#F96A24]/20 px-1.5 py-0.5 font-mono-num text-[10px] font-semibold text-[#F96A24] hover:bg-[#F96A24] hover:text-white"
              >
                紀錄提領
              </button>
            ) : (
              <span className="font-mono-num text-[10px]">現金流</span>
            )}
          </div>
          <div className="mt-1.5 font-mono-num text-2xl font-bold text-[#F96A24]">
            {hideBalance ? '••••••••' : fmtMoney(summary.total_skimmed_profit_usd, ccy)}
          </div>
          <div className="mt-1 font-mono-num text-[11px] text-[#848E9C]">
            累計已實現 {hideBalance ? '••••' : fmtSignedMoney(summary.total_realized_pnl_usd, ccy)}
          </div>
        </div>
      </div>

      {/* Safe Withdrawable Cash Panel (Anti-Default Transfer Calculator) */}
      <div className="rounded-xl border border-sky-500/35 bg-[#121316] p-4">
        <div className="flex flex-wrap items-start justify-between gap-3">
          <div className="min-w-0">
            <div className="flex flex-wrap items-center gap-2 text-xs">
              <span className="flex items-center gap-1.5 font-bold text-sky-300">
                <ArrowDownToLine className="h-3.5 w-3.5" />
                {isSimAccount ? '模擬可安全轉出資金' : '可安全轉出資金（防違約交割）'}
              </span>
              {!showWithdrawable ? (
                <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                  {withdrawableFailed ? '金額更新失敗，請重新試算' : '對帳未完成，請先同步並核對帳款'}
                </span>
              ) : withdrawable ? (
                withdrawable.broker_verified ? (
                  withdrawable.settlement_fallback ? (
                    <span className="rounded bg-sky-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-sky-300">
                      帳本＋餘額補償核對
                    </span>
                  ) : (
                    <span className="rounded bg-[#00B578]/15 px-1.5 py-0.5 text-[10px] font-semibold text-[#00B578]">
                      {withdrawable.is_live ? '已核對實盤交割戶' : '模擬帳本計算'}
                    </span>
                  )
                ) : (
                  <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                    待驗證·暫保底為 0
                  </span>
                )
              ) : null}
            </div>
            <div className="mt-1.5 flex flex-wrap items-baseline gap-2.5">
              <span className="font-mono-num text-2xl font-bold text-sky-300">
                {hideBalance
                  ? '••••••••'
                  : !showWithdrawable
                  ? '待確認'
                  : withdrawable
                  ? withdrawable.broker_verified
                    ? fmtMoney(withdrawable.safe_withdrawable_usd, ccy)
                    : '待確認'
                  : loadingWithdrawable
                  ? '計算中...'
                  : '—'}
              </span>
              {showWithdrawable && !hideBalance && withdrawable?.broker_verified && (
                <span className="font-mono-num text-xs text-[#848E9C]">
                  ≈ {fmtAltMoney(withdrawable.safe_withdrawable_usd, ccy, fxRate)}
                </span>
              )}
            </div>
            {showWithdrawable && withdrawable?.broker_verified && withdrawable.active_bots_reserve_usd > 0 && (
              <div className="mt-1 font-mono-num text-[11px] text-amber-300">
                若保留運行中機器人後續加碼預備金（
                {hideBalance ? '••••' : fmtMoney(withdrawable.active_bots_reserve_usd, ccy)}
                ），建議最多轉出：
                <strong className="ml-1 text-white">
                  {hideBalance ? '••••' : fmtMoney(withdrawable.safe_after_bots_usd, ccy)}
                </strong>
              </div>
            )}
          </div>

          <div className="flex flex-wrap items-center gap-2">
            {hasCashDeficit && (
              <button
                type="button"
                onClick={() => setDeficitAckOpen(true)}
                className="inline-flex items-center gap-1 rounded-lg bg-[#F96A24] px-3 py-1.5 text-xs font-bold text-white hover:bg-[#FF7A38]"
              >
                <AlertTriangle className="h-3.5 w-3.5" />
                資金短少（{hideBalance ? '••••' : fmtSignedMoney(effectiveDeficitDiff, ccy)}）填寫原因解除警示
              </button>
            )}
            <button
              type="button"
              disabled={loadingWithdrawable}
              onClick={handleRefreshWithdrawable}
              className="inline-flex items-center gap-1 rounded-lg bg-[#1B1D22] px-2.5 py-1.5 text-[11px] font-medium text-[#B7BDC6] hover:bg-[#2B2F36] hover:text-white disabled:opacity-50"
              title="即時向券商重算可安全轉出金額"
            >
              <RefreshCw className={`h-3 w-3 ${loadingWithdrawable ? 'animate-spin' : ''}`} />
              重新試算
            </button>
          </div>
        </div>

        {showWithdrawable && withdrawable && (
          <div className="mt-3 grid grid-cols-1 gap-2 font-mono-num text-xs sm:grid-cols-3">
            <div className="rounded-lg bg-[#16181D] p-2.5">
              <div className="text-[10px] text-[#848E9C]">
                {!withdrawable.is_live
                  ? '本機資金池合計'
                  : withdrawable.broker_verified
                  ? '券商實際淨餘額'
                  : '券商帳面餘額（待核對）'}
              </div>
              <div className="mt-0.5 font-bold text-white">
                {hideBalance
                  ? '••••'
                  : !withdrawable.is_live
                  ? fmtMoney(withdrawable.local_expected_broker_usd, ccy)
                  : !withdrawable.broker_verified
                  ? withdrawable.broker_total_cash_usd != null || withdrawable.broker_available_cash_usd != null
                    ? fmtMoney(withdrawable.broker_total_cash_usd ?? withdrawable.broker_available_cash_usd ?? 0, ccy)
                    : '待連線確認'
                  : fmtMoney(
                      withdrawable.effective_broker_cash_usd ??
                        withdrawable.broker_total_cash_usd ??
                        withdrawable.broker_available_cash_usd ??
                        0,
                      ccy
                    )}
              </div>
            </div>
            <div className="rounded-lg bg-[#16181D] p-2.5">
              <div className="text-[10px] text-[#848E9C]">
                在途買單／補償圈存
                {withdrawable.open_orders_count > 0 ? ` (${withdrawable.open_orders_count}筆)` : ''}
              </div>
              <div
                className={`mt-0.5 font-bold ${
                  withdrawable.buy_reservations_usd > 0 ? 'text-[#F96A24]' : 'text-[#848E9C]'
                }`}
              >
                {hideBalance
                  ? '••••'
                  : withdrawable.buy_reservations_usd > 0
                  ? `-${fmtMoney(withdrawable.buy_reservations_usd, ccy)}`
                  : fmtMoney(0, ccy)}
              </div>
            </div>
            <div className="rounded-lg bg-[#16181D] p-2.5">
              <div className="text-[10px] text-[#848E9C]">含可領抽水池</div>
              <div className="mt-0.5 font-bold text-[#B7BDC6]">
                {hideBalance ? '••••' : fmtMoney(withdrawable.skimmed_cash_pool_usd, ccy)}
              </div>
            </div>
          </div>
        )}

        {showWithdrawable && withdrawable?.note && (
          <div
            className={`mt-2 text-[11px] ${
              withdrawable.broker_verified ? 'text-[#848E9C]' : 'text-amber-300'
            }`}
          >
            {withdrawable.broker_verified ? 'ℹ️ ' : '⚠️ '}
            {orderNotice(withdrawable.note)}
            {withdrawable.broker_verified && withdrawable.is_live
              ? '。若實際轉出後出現資金短少警示，可點「填寫原因並解除警示」將帳本向下對齊。'
              : !withdrawable.broker_verified && withdrawable.is_live
              ? '（背景每 15 秒自動與券商 API 重新對齊，恢復後將自動清除警示）'
              : ''}
          </div>
        )}
      </div>

      {/* Three-Pool Allocation & SinoPac Monthly Cap */}
      <div className="grid grid-cols-1 gap-3 lg:grid-cols-12">
        <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4 lg:col-span-8">
          <div className="mb-3 flex flex-wrap items-center justify-between gap-2">
            <div>
              <h2 className="text-sm font-bold text-white">
                三資金池配置（50% 寬網格 / 30% 應急 / 20% 核心股）
                {!isLiveAccount && (
                  <span className="ml-2 rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                    {acctLabel}·{isSimAccount ? '模擬帳本' : '獨立帳本'}
                  </span>
                )}
              </h2>
              <p className="text-[11px] text-[#848E9C]">
                {isSimAccount
                  ? '模擬資金可隨時點「調整模擬資金」自由增減，不影響任何實盤帳號'
                  : '總資金自動以「台股實盤淨值＋美股實盤淨值」計算；交割戶現金可點「同步永豐銀行」自動對齊'}
              </p>
            </div>
            {!editing ? (
              <button
                type="button"
                onClick={openEdit}
                className="inline-flex items-center gap-1 rounded-lg bg-[#1B1D22] px-3 py-1.5 text-xs font-medium text-white hover:bg-[#2B2F36]"
              >
                <Edit3 className="h-3.5 w-3.5" /> {isSimAccount ? '調整模擬資金' : '調整餘額'}
              </button>
            ) : (
              <div className="flex gap-1.5">
                <button
                  type="button"
                  onClick={() => setEditing(false)}
                  className="inline-flex items-center gap-1 rounded-lg bg-[#1B1D22] px-2.5 py-1.5 text-xs text-[#B7BDC6]"
                >
                  <X className="h-3.5 w-3.5" /> 取消
                </button>
                <button
                  type="button"
                  disabled={saving}
                  onClick={handleSave}
                  className="inline-flex items-center gap-1 rounded-lg bg-[#F96A24] px-3 py-1.5 text-xs font-bold text-white"
                >
                  <Save className="h-3.5 w-3.5" /> 儲存
                </button>
              </div>
            )}
          </div>

          <div className="flex h-3 w-full overflow-hidden rounded-full bg-[#1B1D22]">
            <div className="bg-[#F96A24]" style={{ width: `${gridPct}%` }} />
            <div className="bg-[#00B578]" style={{ width: `${emergencyPct}%` }} />
            <div className="bg-sky-400" style={{ width: `${corePct}%` }} />
            {customEtfPct > 0 && (
              <div className="bg-violet-400" style={{ width: `${customEtfPct}%` }} />
            )}
          </div>

          <div className="mt-3 grid grid-cols-2 gap-2 sm:grid-cols-4 font-mono-num text-xs">
            <div className="rounded-lg bg-[#16181D] p-2.5">
              <div className="text-[11px] text-[#F96A24]">寬網格池 ({gridPct}%)</div>
              <div className="mt-0.5 text-sm font-bold text-white">
                {hideBalance ? '••••' : fmtMoney(gridTotal, ccy)}
              </div>
              <div className="text-[10px] text-[#848E9C]">
                {hideBalance ? '已隱藏' : `≈ ${fmtAltMoney(gridTotal, ccy, fxRate)}`}
              </div>
            </div>
            <div className="rounded-lg bg-[#16181D] p-2.5">
              <div className="text-[11px] text-[#00B578]">應急預備金 ({emergencyPct}%)</div>
              <div className="mt-0.5 text-sm font-bold text-white">
                {hideBalance ? '••••' : fmtMoney(emergencyTotal, ccy)}
              </div>
              <div className="text-[10px] text-[#848E9C]">
                {hideBalance ? '已隱藏' : `≈ ${fmtAltMoney(emergencyTotal, ccy, fxRate)}`}
              </div>
            </div>
            <div className="rounded-lg bg-[#16181D] p-2.5">
              <div className="text-[11px] text-sky-400">核心個股／手動 ({corePct}%)</div>
              <div className="mt-0.5 text-sm font-bold text-white">
                {hideBalance ? '••••' : fmtMoney(coreTotal, ccy)}
              </div>
              <div className="text-[10px] text-[#848E9C]">
                {hideBalance ? '已隱藏' : `≈ ${fmtAltMoney(coreTotal, ccy, fxRate)}`}
              </div>
            </div>
            <div className="rounded-lg bg-[#16181D] p-2.5">
              <div className="text-[11px] text-violet-400">自組主題 ETF ({customEtfPct}%)</div>
              <div className="mt-0.5 text-sm font-bold text-white">
                {hideBalance ? '••••' : fmtMoney(customEtfTotal, ccy)}
              </div>
              <div className="text-[10px] text-[#848E9C]">
                {hideBalance ? '已隱藏' : `≈ ${fmtAltMoney(customEtfTotal, ccy, fxRate)}`}
              </div>
            </div>
          </div>

          {editing && (
            <div className="mt-3 grid grid-cols-2 gap-2.5 rounded-lg border border-[#F96A24]/40 bg-[#0E1013] p-3 sm:grid-cols-4 text-xs">
              {isLiveAccount ? (
                <div className="flex flex-col justify-between">
                  <span className="text-[10px] text-[#848E9C]">總資金（台股＋美股淨值）</span>
                  <div
                    className={`mt-1 w-full rounded border border-[#22252C] bg-[#14161B] px-2 py-1.5 font-mono-num ${
                      liveSummary?.degraded ? 'text-[#F0B90B]' : 'text-[#00B578]'
                    }`}
                    title="實盤總資金自動由台股實盤淨值加美股實盤淨值即時計算"
                  >
                    {hideBalance
                      ? '••••'
                      : liveSummary?.degraded
                      ? '實盤讀取異常'
                      : isTw && liveNetWorthTwd != null
                      ? fmtNativeTwd(liveNetWorthTwd, 0)
                      : liveNetWorthUsd != null
                      ? fmtUsd(liveNetWorthUsd)
                      : fmtMoney(pools.total_capital_usd, ccy)}
                  </div>
                </div>
              ) : (
                <label>
                  <span className="text-[10px] text-[#848E9C]">總資本基準 ({ccy})</span>
                  <input
                    type="number"
                    value={draft.total_capital_usd}
                    onChange={(e) =>
                      setDraft({ ...draft, total_capital_usd: Number(e.target.value) || 0 })
                    }
                    className="mt-1 w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-2 py-1.5 font-mono-num text-white"
                  />
                </label>
              )}
              <label>
                <span className="text-[10px] text-[#848E9C]">
                  {isSimAccount ? '模擬' : ''}
                  {isTw ? '交割戶可用台幣 (NT$)' : '交割戶可用美元 (USD)'}
                </span>
                <input
                  type="number"
                  value={draft.broker_cash_usd}
                  onChange={(e) =>
                    setDraft({ ...draft, broker_cash_usd: Number(e.target.value) || 0 })
                  }
                  className="mt-1 w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-2 py-1.5 font-mono-num text-white"
                />
              </label>
              <label>
                <span className="text-[10px] text-[#848E9C]">銀行應急預備金 ({ccy})</span>
                <input
                  type="number"
                  value={draft.emergency_cash_usd}
                  onChange={(e) =>
                    setDraft({ ...draft, emergency_cash_usd: Number(e.target.value) || 0 })
                  }
                  className="mt-1 w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-2 py-1.5 font-mono-num text-white"
                />
              </label>
              <label>
                <span className="text-[10px] text-[#848E9C]">
                  {isTw ? '債券 ETF / 現金停泊 (NT$)' : 'SGOV 短債停泊 (USD)'}
                </span>
                <input
                  type="number"
                  value={draft.sgov_parked_usd}
                  onChange={(e) =>
                    setDraft({ ...draft, sgov_parked_usd: Number(e.target.value) || 0 })
                  }
                  className="mt-1 w-full rounded border border-[#2B2F36] bg-[#1B1D22] px-2 py-1.5 font-mono-num text-white"
                />
              </label>
            </div>
          )}
        </div>

        {/* Right Card: TW Fee + Streaming Quota Monitor OR US SinoPac $50k Monthly Quota */}
        <div className="flex flex-col justify-between rounded-xl border border-[#22252C] bg-[#121316] p-4 lg:col-span-4">
          {isTw ? (
            <>
              <div>
                <div className="flex items-center justify-between text-xs">
                  <span className="flex items-center gap-1.5 font-bold text-white">
                    <Radio className="h-4 w-4 text-sky-400" /> 台股手續費折扣{isSimAccount && acctId === 'paper_tw' ? ' · 紙上模擬' : ' · 永豐 API 訂閱監控'}
                  </span>
                  <span className="rounded bg-[#00B578]/15 px-1.5 py-0.5 font-mono-num text-[10px] font-bold text-[#00B578]">
                    {Math.round((settings.tw_fee_discount ?? 0.2) * 100) / 10} 折
                  </span>
                </div>
                <div className="mt-2.5 grid grid-cols-2 gap-2 font-mono-num text-xs">
                  <div className="rounded-lg bg-[#16181D] p-2">
                    <div className="text-[10px] text-[#848E9C]">即時推播訂閱</div>
                    <div className="mt-0.5 text-sm font-bold text-sky-300">
                      {broker.subscribed_count ?? 0} / {broker.subscription_limit ?? 150} 檔
                    </div>
                  </div>
                  <div className="rounded-lg bg-[#16181D] p-2">
                    <div className="text-[10px] text-[#848E9C]">本月成交額</div>
                    <div className="mt-0.5 text-sm font-bold text-white">
                      {hideBalance ? '••••' : fmtNativeTwd(summary.monthly_traded_volume_usd, 0)}
                    </div>
                  </div>
                </div>
                {broker.usage_limit_bytes != null && broker.usage_limit_bytes > 0 && (
                  <div className="mt-2.5">
                    <div className="flex justify-between font-mono-num text-[10px] text-[#848E9C]">
                      <span>API 主動流量</span>
                      <span>
                        {fmtBytes(broker.usage_bytes)} / {fmtBytes(broker.usage_limit_bytes)}
                      </span>
                    </div>
                    <div className="mt-1 h-1.5 w-full overflow-hidden rounded-full bg-[#1B1D22]">
                      <div
                        className="h-full bg-sky-400"
                        style={{
                          width: `${Math.min(
                            ((broker.usage_bytes ?? 0) / broker.usage_limit_bytes) * 100,
                            100
                          )}%`,
                        }}
                      />
                    </div>
                  </div>
                )}
              </div>
              <p className="mt-3 text-[11px] text-[#848E9C]">
                零股低收 <strong className="font-mono-num text-white">NT${settings.tw_odd_lot_min_fee_twd ?? 1}</strong> ·
                整張低收 <strong className="font-mono-num text-white">NT${settings.tw_common_lot_min_fee_twd ?? 20}</strong>；
                整數張走整股、餘數走盤中零股一次送齊；訂閱推播 0 主動流量。
              </p>
            </>
          ) : (
            <>
              <div>
                <div className="flex items-center justify-between text-xs">
                  <span className="flex items-center gap-1.5 font-bold text-white">
                    <Gauge className="h-4 w-4 text-[#F96A24]" /> {acctId === 'ibkr' ? `月優惠額度（${settings.fee_rate_pct}%）` : `永豐 ${settings.fee_rate_pct}% 免低收月額度`}
                  </span>
                  <span className="font-mono-num font-bold text-[#F96A24]">
                    {summary.monthly_quota_pct}%
                  </span>
                </div>
                <div className="mt-3 font-mono-num text-xl font-bold text-white">
                  {hideBalance ? '••••' : fmtUsd(summary.monthly_traded_volume_usd, 0)}{' '}
                  <span className="text-xs font-normal text-[#848E9C]">
                    / {fmtUsd(summary.monthly_fee_cap_usd, 0)}
                  </span>
                </div>
                <div className="mt-2.5 h-2 w-full overflow-hidden rounded-full bg-[#1B1D22]">
                  <div
                    className={`h-full ${
                      summary.monthly_quota_pct >= 100
                        ? 'bg-[#F23645]'
                        : summary.monthly_quota_pct >= 80
                        ? 'bg-[#F96A24]'
                        : 'bg-[#00B578]'
                    }`}
                    style={{ width: `${quotaPct}%` }}
                  />
                </div>
              </div>
              <div className="mt-3 space-y-1 text-[11px] text-[#848E9C]">
                <p>
                  本月尚餘{' '}
                  <strong className="font-mono-num text-white">
                    {hideBalance
                      ? '••••'
                      : fmtUsd(Math.max(summary.monthly_fee_cap_usd - summary.monthly_traded_volume_usd, 0), 0)}
                  </strong>{' '}
                  優惠額度；超額下單時試算卡會自動改按牌告費率警示。
                </p>
                {broker.connected && (broker.subscribed_count != null || broker.usage_limit_bytes != null) && (
                  <div className="flex items-center justify-between border-t border-[#1F2229] pt-1.5 font-mono-num text-[10px] text-sky-300">
                    <span>即時訂閱 {broker.subscribed_count ?? 0}/{broker.subscription_limit ?? 150} 檔</span>
                    {broker.usage_limit_bytes != null && (
                      <span>
                        流量 {fmtBytes(broker.usage_bytes)}/{fmtBytes(broker.usage_limit_bytes)}
                      </span>
                    )}
                  </div>
                )}
              </div>
            </>
          )}
        </div>
      </div>

      {/* Unified Holdings Overview (Bots + Custom ETFs + Manual Spot) */}
      <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4">
        <div className="mb-3 flex items-center justify-between gap-2">
          <h3 className="text-sm font-bold text-white">
            全部持倉一覽（機器人 ＋ 自組 ETF ＋ 手動現股）
          </h3>
          {onOpenCustomETF && (
            <button
              type="button"
              onClick={onOpenCustomETF}
              className="text-[11px] font-semibold text-violet-300 hover:underline"
            >
              管理自組 ETF →
            </button>
          )}
        </div>
        <div className="grid grid-cols-1 gap-2 sm:grid-cols-2 lg:grid-cols-3">
          {heldCustomEtfs.map((etf) => {
            const navVerified = etf.nav_verified !== false
            return (
            <button
              key={`etfh-${etf.id}`}
              type="button"
              onClick={() => onOpenTrade(etf.ticker, 'spot', etf.id)}
              className="flex items-center justify-between rounded-lg border border-[#22252C] bg-[#16181D] p-3 text-left hover:border-violet-400/60"
            >
              <div>
                <div className="flex items-center gap-1.5">
                  <span className="font-mono-num text-sm font-bold text-white">
                    ${etf.ticker}
                  </span>
                  <span className="rounded bg-violet-500/20 px-1.5 py-0.5 text-[10px] text-violet-300">
                    自組 ETF
                  </span>
                  {!navVerified && (
                    <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[9px] font-bold text-amber-300">
                      未驗證
                    </span>
                  )}
                </div>
                <div className="mt-0.5 font-mono-num text-[11px] text-[#848E9C]">
                  {etf.constituents.filter((c) => c.shares > 0).length} 檔成分股 · NAV{' '}
                  {navVerified ? etf.virtual_nav.toFixed(2) : '—'}
                </div>
              </div>
              <div className="text-right font-mono-num">
                <div className="text-sm font-bold text-white">
                  {hideBalance ? '••••' : fmtMoney(etf.market_value_usd, ccy)}
                </div>
                <div className={`text-[11px] ${colors.pnlText(etf.unrealized_pnl_usd)}`}>
                  {hideBalance
                    ? `•••• (${fmtSignedPct(etf.unrealized_pnl_pct)})`
                    : `${fmtSignedMoney(etf.unrealized_pnl_usd, ccy)} (${fmtSignedPct(etf.unrealized_pnl_pct)})`}
                </div>
              </div>
            </button>
            )
          })}
          {bots
            .filter((b) => b.total_shares > 0)
            .map((b) => (
              <button
                key={`bh-${b.id}`}
                type="button"
                onClick={() => onOpenTrade(b.symbol, 'bot', b.custom_etf_id)}
                className="flex items-center justify-between rounded-lg border border-[#22252C] bg-[#16181D] p-3 text-left hover:border-[#F96A24]/50"
              >
                <div>
                  <div className="flex items-center gap-1.5">
                    <span className="font-mono-num text-sm font-bold text-white">{b.symbol}</span>
                    <span className="rounded bg-[#F96A24]/18 px-1.5 py-0.5 text-[10px] text-[#F96A24]">
                      機器人
                    </span>
                    {b.custom_etf_id && <EtfBadge />}
                  </div>
                  <div className="mt-0.5 font-mono-num text-[11px] text-[#848E9C]">
                    {hideBalance
                      ? '•••• 股 · 均價 ••••'
                      : `${b.total_shares.toLocaleString()} 股 · 均價 ${fmtBotPrice(b, b.avg_cost, ccy)}`}
                  </div>
                </div>
                <div className="text-right font-mono-num">
                  <div className="text-sm font-bold text-white">
                    {hideBalance ? '••••' : fmtMoney(b.market_value_usd, ccy)}
                  </div>
                  <div className={`text-[11px] ${colors.pnlText(b.unrealized_pnl_usd)}`}>
                    {hideBalance
                      ? `•••• (${fmtSignedPct(b.unrealized_pnl_pct)})`
                      : `${fmtSignedMoney(b.unrealized_pnl_usd, ccy)} (${fmtSignedPct(b.unrealized_pnl_pct)})`}
                  </div>
                </div>
              </button>
            ))}

          {manualPositions.map((m) => {
            const pSum = summarizeProtectionPlan(positionProtections[m.symbol.toUpperCase()])
            return (
            <div
              key={`mh-${m.symbol}`}
              role="button"
              tabIndex={0}
              onClick={() => onOpenTrade(m.symbol, 'spot')}
              onKeyDown={(e) => {
                if (e.key === 'Enter' || e.key === ' ') {
                  e.preventDefault()
                  onOpenTrade(m.symbol, 'spot')
                }
              }}
              className="flex cursor-pointer flex-col justify-between gap-2 rounded-lg border border-[#22252C] bg-[#16181D] p-3 text-left transition hover:border-sky-400/50"
            >
              <div className="flex items-start justify-between gap-2">
                <div>
                  <div className="flex flex-wrap items-center gap-1.5">
                    <span className="font-mono-num text-sm font-bold text-white">{m.symbol}</span>
                    <span className="rounded bg-sky-500/18 px-1.5 py-0.5 text-[10px] text-sky-400">
                      手動現股
                    </span>
                    {pSum.badgeText && (
                      <span className="rounded bg-emerald-500/18 px-1.5 py-0.5 font-mono-num text-[9px] font-semibold text-emerald-300">
                        {pSum.badgeText}
                      </span>
                    )}
                  </div>
                  <div className="mt-0.5 font-mono-num text-[11px] text-[#848E9C]">
                    {hideBalance
                      ? '•••• 股 · 均價 ••••'
                      : `${m.shares.toLocaleString()} 股 · 均價 ${fmtPrice(m.avg_cost, ccy)}`}
                  </div>
                </div>
                <div className="text-right font-mono-num">
                  <div className="text-sm font-bold text-white">
                    {hideBalance ? '••••' : fmtMoney(m.market_value_usd, ccy)}
                  </div>
                  <div className={`text-[11px] ${colors.pnlText(m.unrealized_pnl_usd)}`}>
                    {hideBalance
                      ? `•••• (${fmtSignedPct(m.unrealized_pnl_pct)})`
                      : `${fmtSignedMoney(m.unrealized_pnl_usd, ccy)} (${fmtSignedPct(m.unrealized_pnl_pct)})`}
                  </div>
                </div>
              </div>
              <div className="flex items-center justify-between border-t border-[#22252C]/80 pt-1.5 text-[10px]">
                <span className="text-[#848E9C]">點擊看 K 線</span>
                {onOpenProtection && (
                  <button
                    type="button"
                    onClick={(e) => {
                      e.stopPropagation()
                      onOpenProtection(m.symbol)
                    }}
                    className={`inline-flex items-center gap-1 rounded px-2 py-0.5 font-semibold ${
                      pSum.badgeText
                        ? 'bg-emerald-500/20 text-emerald-300 hover:bg-emerald-500 hover:text-white'
                        : 'bg-sky-500/15 text-sky-300 hover:bg-sky-500 hover:text-white'
                    }`}
                  >
                    <Shield className="h-3 w-3" />
                    {pSum.badgeText ? '管理止盈止損' : '設止盈止損'}
                  </button>
                )}
              </div>
            </div>
            )
          })}

          {bots.every((b) => b.total_shares === 0) &&
            manualPositions.length === 0 &&
            heldCustomEtfs.length === 0 && (
              <div className="col-span-full py-6 text-center text-xs text-[#5E6673]">
                目前全部為{isTw ? '台幣' : '美元'}現金部位，尚未建立持倉
              </div>
            )}
        </div>
      </div>

      {/* Skimming Ledger & Orders Table with CSV Export */}
      <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4">
        <div className="mb-3 flex flex-wrap items-center justify-between gap-2">
          <div className="flex gap-2">
            <button
              type="button"
              onClick={() => setTab('ledger')}
              className={`inline-flex items-center gap-1.5 rounded-lg px-3 py-1.5 text-xs font-semibold ${
                tab === 'ledger' ? 'bg-[#F96A24] text-white' : 'bg-[#1B1D22] text-[#848E9C]'
              }`}
            >
              <Banknote className="h-3.5 w-3.5" /> 利潤抽水帳本 ({ledger.length})
            </button>
            <button
              type="button"
              onClick={() => setTab('orders')}
              className={`inline-flex items-center gap-1.5 rounded-lg px-3 py-1.5 text-xs font-semibold ${
                tab === 'orders' ? 'bg-[#F96A24] text-white' : 'bg-[#1B1D22] text-[#848E9C]'
              }`}
            >
              <ClipboardList className="h-3.5 w-3.5" /> 委託紀錄 ({orders.length})
            </button>
          </div>

          <button
            type="button"
            onClick={() => downloadLedgerCsv(acctId).catch(() => {})}
            className="inline-flex items-center gap-1 rounded-lg border border-[#00B578]/40 bg-[#00B578]/12 px-3 py-1.5 text-xs font-semibold text-[#00B578] hover:bg-[#00B578]/20"
          >
            <ArrowDownToLine className="h-3.5 w-3.5" /> 匯出 CSV
          </button>
        </div>

        {tab === 'ledger' ? (
          ledger.length === 0 ? (
            <div className="py-8 text-center text-xs text-[#5E6673]">
              {feeds.ledgerFailed ? '資金流水帳待更新' : '尚無停利抽水紀錄'}
            </div>
          ) : (
            <div className="space-y-2">
              {ledger.map((e) => {
                const isSystemAudit = e.bot_id === 'system'
                return (
                  <div
                    key={e.id}
                    className="flex flex-col justify-between gap-2 rounded-lg border border-[#1E2128] bg-[#16181D] p-3 text-xs sm:flex-row sm:items-center"
                  >
                    <div>
                      <span className="font-mono-num font-bold text-white">{e.symbol}</span>
                      {isSystemAudit && (
                        <span className="ml-1.5 rounded bg-sky-500/15 px-1.5 py-0.5 text-[10px] font-semibold text-sky-300">
                          {e.bot_name || '資金稽核'}
                        </span>
                      )}
                      <span className="ml-2 text-[#B7BDC6]">{e.tier_label}</span>
                      <div className="mt-0.5 font-mono-num text-[11px] text-[#848E9C]">
                        {isSystemAudit
                          ? `紀錄時間 · ${fmtShortTime(e.created_at)}`
                          : hideBalance
                          ? `•••• 股 @ ${fmtPrice(e.sell_price, ccy)}（均價 •••• · 費 ••••）· ${fmtShortTime(e.created_at)}`
                          : `${e.shares_sold.toLocaleString()} 股 @ ${fmtPrice(e.sell_price, ccy)}（均價 ${fmtPrice(e.avg_cost, ccy)} · 費 ${fmtMoney(e.fee_usd, ccy)}）· ${fmtShortTime(e.created_at)}`}
                      </div>
                    </div>
                    {isSystemAudit ? (
                      <div className="flex gap-4 font-mono-num">
                        <div>
                          <div className="text-[10px] text-[#848E9C]">資金變動</div>
                          <div className="font-bold text-[#F96A24]">
                            {hideBalance
                              ? '••••'
                              : fmtSignedMoney(
                                  e.principal_returned_usd !== 0
                                    ? e.principal_returned_usd
                                    : e.profit_skimmed_usd,
                                  ccy
                                )}
                          </div>
                        </div>
                      </div>
                    ) : (
                      <div className="flex gap-4 font-mono-num">
                        <div>
                          <div className="text-[10px] text-[#848E9C]">淨利</div>
                          <div className={`font-bold ${colors.pnlText(e.realized_profit_usd)}`}>
                            {hideBalance ? '••••' : fmtSignedMoney(e.realized_profit_usd, ccy)}
                          </div>
                        </div>
                        <div>
                          <div className="text-[10px] text-[#F96A24]">抽水現金</div>
                          <div className="font-bold text-[#F96A24]">
                            {hideBalance ? '••••' : `+${fmtMoney(e.profit_skimmed_usd, ccy)}`}
                          </div>
                        </div>
                      </div>
                    )}
                  </div>
                )
              })}
            </div>
          )
        ) : orders.length === 0 ? (
          <div className="py-8 text-center text-xs text-[#5E6673]">{feeds.ordersFailed ? '委託紀錄待更新' : '尚無委託紀錄'}</div>
        ) : (
          <div className="space-y-1.5">
            {orders.map((o) => (
              <div
                key={o.id}
                className="flex flex-col justify-between gap-1.5 rounded-lg border border-[#1E2128] bg-[#16181D] p-3 text-xs sm:flex-row sm:items-center"
              >
                <div>
                  <span
                    className={`mr-1.5 rounded px-1.5 py-0.5 text-[10px] font-bold ${
                      o.action === 'BUY'
                        ? 'bg-[#00B578]/20 text-[#00B578]'
                        : 'bg-[#F23645]/20 text-[#F23645]'
                    }`}
                  >
                    {o.action === 'BUY' ? '買進' : '賣出'}
                  </span>
                  <span className="font-mono-num font-bold text-white">{o.symbol}</span>
                  <span className="ml-2 text-[11px] text-[#848E9C]">{orderNotice(o.note, o, '')}</span>
                </div>
                <div className="font-mono-num text-right">
                  <span className="font-bold text-white">
                    {hideBalance
                      ? `•••• 股 @ ${fmtPrice(o.fill_price ?? o.limit_price, ccy)}`
                      : `${o.quantity.toLocaleString()} 股 @ ${fmtPrice(o.fill_price ?? o.limit_price, ccy)}`}
                  </span>
                  <span className="ml-2 text-[11px] text-[#848E9C]">
                    {hideBalance ? '••••' : fmtMoney(o.notional_usd, ccy)} · {fmtShortTime(o.created_at)}
                  </span>
                </div>
              </div>
            ))}
          </div>
        )}
      </div>

      <CashDeficitAckModal
        open={deficitAckOpen}
        onClose={() => setDeficitAckOpen(false)}
        accountId={acctId}
        accountLabel={acctLabel}
        currency={ccy}
        hideBalance={hideBalance}
        skimmedPool={pools.skimmed_cash_pool_usd}
        brokerCash={(showWithdrawable ? withdrawable?.effective_broker_cash_usd : null) ??
          brokerCashForReview(dashboard.reconciliation)}
        localExpected={withdrawable?.local_expected_broker_usd ?? reconCash?.local_expected_broker_usd ?? null}
        diffAmount={hasCashDeficit ? effectiveDeficitDiff : null}
        twT0Unconfirmed={Boolean(isTw && reconCash?.tw_t0_debit_unconfirmed)}
        twT0PendingAmount={reconCash?.tw_t0_pending_amount_twd ?? null}
        twT0PendingSide={reconCash?.tw_t0_pending_side ?? ''}
        onRefresh={onRefresh}
        onAcknowledged={async (res) => {
          await onRefresh(res.reconciliation)
          onNotify?.(hideBalance ? (res.delta_usd === 0 ? res.message : `已登記資金短少原因「${res.reason}」並完成帳本對齊`) : res.message)
        }}
      />
    </div>
  )
}
