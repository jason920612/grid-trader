import { useEffect, useLayoutEffect, useRef, useState } from 'react'
import { createPortal } from 'react-dom'
import {
  Activity,
  AlertTriangle,
  Check,
  ChevronDown,
  Database as DbIcon,
  Layers,
  Radio,
  ShieldAlert,
  ShieldCheck,
  Wallet,
  X,
} from 'lucide-react'
import type { AccountSummary, BrokerType, GlobalLiveSummary } from '../types'
import { accountProtection, formatMonitorStatusZh } from '../utils/cashDisplay'
import { orderNotice } from '../utils/orderNotice'
import { useBackHandler } from '../utils/backStack'
import { GlobalLiveBreakdown } from './GlobalLiveBreakdown'
import {
  accountCurrency,
  fmtMoney,
  fmtNativeTwd,
  fmtTwd,
  fmtUsd,
  isLiveAccount,
  isSimAccount,
  isTwAccount,
} from '../utils/format'

interface AccountSwitcherProps {
  currentAccountId: BrokerType
  currentLabel?: string
  accounts: AccountSummary[]
  globalLiveSummary?: GlobalLiveSummary | null
  fxRate?: number
  hideBalance?: boolean
  compact?: boolean
  onSwitchAccount: (accountId: BrokerType, confirmLiveSwitch?: boolean) => Promise<void>
  onKillAllLive: () => Promise<{ ok: boolean; summary: string } | void>
}

const LIVE_CONFIRM_COOLDOWN_MS = 350

const ACCOUNT_STYLES: Record<
  BrokerType,
  {
    pillBg: string
    dotBg: string
    borderActive: string
    badgeText: string
    subtitle: string
    shortCode: string
    marketBadge: string
  }
> = {
  paper: {
    pillBg: 'bg-[#F96A24]/15 text-[#F96A24] border-[#F96A24]/35 hover:bg-[#F96A24]/25',
    dotBg: 'bg-[#F96A24]',
    borderActive: 'border-[#F96A24] bg-[#F96A24]/10',
    badgeText: '美股紙上模擬沙盒',
    subtitle: '本機獨立美股模擬帳本（USD），支援價位滑桿測試，不影響實盤資料',
    shortCode: 'US·PAPER',
    marketBadge: 'USD',
  },
  shioaji_sim: {
    pillBg: 'bg-sky-500/15 text-sky-300 border-sky-500/35 hover:bg-sky-500/25',
    dotBg: 'bg-sky-400',
    borderActive: 'border-sky-400 bg-sky-500/10',
    badgeText: '永豐美股模擬環境',
    subtitle: '串接永豐 Shioaji 官方模擬盤測試美股複委託下單、推播訂閱與對帳',
    shortCode: 'US·SIM',
    marketBadge: 'USD',
  },
  shioaji_live: {
    pillBg: 'bg-[#F23645]/20 text-[#FF6B77] border-[#F23645]/55 hover:bg-[#F23645]/30',
    dotBg: 'bg-[#F23645]',
    borderActive: 'border-[#F23645] bg-[#F23645]/12',
    badgeText: '永豐美股複委託實盤',
    subtitle: '真實資金美股 H 帳戶（需 CA 憑證），切換其他帳號不會中斷背景保護',
    shortCode: 'US·LIVE',
    marketBadge: 'USD',
  },
  ibkr: {
    pillBg: 'bg-purple-500/15 text-purple-300 border-purple-500/35 hover:bg-purple-500/25',
    dotBg: 'bg-purple-400',
    borderActive: 'border-purple-400 bg-purple-500/10',
    badgeText: 'IBKR 美股（第二階段）',
    subtitle: '預留第二階段美股券商帳號，獨立帳本與風控設定隔離',
    shortCode: 'US·IBKR',
    marketBadge: 'USD',
  },
  paper_tw: {
    pillBg: 'bg-amber-500/15 text-amber-300 border-amber-500/35 hover:bg-amber-500/25',
    dotBg: 'bg-amber-400',
    borderActive: 'border-amber-400 bg-amber-500/10',
    badgeText: '台股紙上模擬沙盒',
    subtitle: '本機獨立台股模擬帳本（TWD），全介面以「股」操作，整股與零股餘數一次送齊',
    shortCode: 'TW·PAPER',
    marketBadge: 'TWD',
  },
  shioaji_tw_sim: {
    pillBg: 'bg-teal-500/15 text-teal-300 border-teal-500/35 hover:bg-teal-500/25',
    dotBg: 'bg-teal-400',
    borderActive: 'border-teal-400 bg-teal-500/10',
    badgeText: '永豐台股模擬環境',
    subtitle: '串接永豐 Shioaji 台股模擬盤（08:30 起 ROD 掛單、09:00–13:30 盤中），即時推播訂閱，整股與零股一次送齊',
    shortCode: 'TW·SIM',
    marketBadge: 'TWD',
  },
  shioaji_tw_live: {
    pillBg: 'bg-rose-600/25 text-rose-300 border-rose-500/60 hover:bg-rose-600/35',
    dotBg: 'bg-rose-500',
    borderActive: 'border-rose-500 bg-rose-500/12',
    badgeText: '永豐台股現股實盤',
    subtitle: '真實資金台股證券 S 帳戶（需 CA 憑證），T+2 交割防違約，08:30 起整股＋零股 ROD 掛單並持續補償直到成交',
    shortCode: 'TW·LIVE',
    marketBadge: 'TWD',
  },
}

const FALLBACK_LABELS: Record<BrokerType, string> = {
  paper: '美股紙上模擬',
  shioaji_sim: '永豐美股模擬',
  shioaji_live: '永豐美股實盤',
  ibkr: 'IBKR 美股',
  paper_tw: '台股紙上模擬',
  shioaji_tw_sim: '永豐台股模擬',
  shioaji_tw_live: '永豐台股實盤',
}

export function AccountSwitcher({
  currentAccountId,
  currentLabel,
  accounts,
  globalLiveSummary,
  fxRate = 32.5,
  hideBalance = false,
  compact = false,
  onSwitchAccount,
  onKillAllLive,
}: AccountSwitcherProps) {
  const liveFxRate = globalLiveSummary?.usd_twd_rate || fxRate
  const [open, setOpen] = useState(false)
  const [breakdownOpen, setBreakdownOpen] = useState(false)
  const [switchingId, setSwitchingId] = useState<BrokerType | null>(null)
  const [pendingLiveConfirmId, setPendingLiveConfirmId] = useState<BrokerType | null>(null)
  const [confirmKillAll, setConfirmKillAll] = useState(false)
  const [killingAll, setKillingAll] = useState(false)
  const [actionErr, setActionErr] = useState<string | null>(null)
  const [killResult, setKillResult] = useState<{ ok: boolean; summary: string } | null>(null)
  const liveConfirmOpenedAtRef = useRef<number>(0)
  const lastLiveConfirmIdRef = useRef<BrokerType | null>(null)
  const liveCancelBtnRef = useRef<HTMLButtonElement | null>(null)
  const killResultRef = useRef<HTMLDivElement | null>(null)

  useLayoutEffect(() => {
    if (killResult) {
      killResultRef.current?.scrollIntoView({ block: 'nearest' })
    }
  }, [killResult])

  if (pendingLiveConfirmId && lastLiveConfirmIdRef.current !== pendingLiveConfirmId) {
    lastLiveConfirmIdRef.current = pendingLiveConfirmId
    liveConfirmOpenedAtRef.current = performance.now()
  } else if (!pendingLiveConfirmId) {
    lastLiveConfirmIdRef.current = null
  }

  // P3-7: Blur underlying card & focus Cancel button on live-account confirmation overlay so
  // accidental Enter or rapid double-tap on an account card can NEVER confirm entering Live unread!
  useLayoutEffect(() => {
    if (!pendingLiveConfirmId) return
    liveConfirmOpenedAtRef.current = performance.now()
    if (document.activeElement instanceof HTMLElement) {
      document.activeElement.blur()
    }
    const t = setTimeout(() => {
      liveCancelBtnRef.current?.focus()
    }, 30)
    return () => clearTimeout(t)
  }, [pendingLiveConfirmId])

  useEffect(() => {
    if (!pendingLiveConfirmId) return
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.repeat && (e.key === 'Enter' || e.key === ' ')) {
        e.preventDefault()
        e.stopPropagation()
        return
      }
      if (e.key === 'Escape' && !e.isComposing && !switchingId) {
        e.preventDefault()
        e.stopPropagation()
        setPendingLiveConfirmId(null)
        setActionErr(null)
      }
    }
    window.addEventListener('keydown', onKeyDown, true)
    return () => window.removeEventListener('keydown', onKeyDown, true)
  }, [pendingLiveConfirmId, switchingId])

  const curStyle = ACCOUNT_STYLES[currentAccountId] || ACCOUNT_STYLES.paper
  const curSummary = accounts.find((a) => a.account_id === currentAccountId)
  const displayLabel =
    currentLabel || curSummary?.label || FALLBACK_LABELS[currentAccountId] || currentAccountId

  const usAccounts = accounts.filter((a) => !isTwAccount(a.account_id))
  const twAccounts = accounts.filter((a) => isTwAccount(a.account_id))

  // P1-5: Exclude killed accounts from green "背景保護中" indicator!
  const otherMonitored = accounts.filter(
    (a) => a.account_id !== currentAccountId && accountProtection(a) === '背景保護中'
  )
  const otherAlertsCount = accounts
    .filter((a) => a.account_id !== currentAccountId)
    .reduce((acc, a) => acc + (a.needs_review_count || 0), 0)

  const forceCloseModal = () => {
    setOpen(false)
    setBreakdownOpen(false)
    setPendingLiveConfirmId(null)
    setConfirmKillAll(false)
    setActionErr(null)
    setKillResult(null)
  }

  const closeModal = () => {
    if (switchingId || killingAll) return
    forceCloseModal()
  }

  // P2-5: Register AccountSwitcher sheet & nested live-confirm overlay on LIFO Android Back stack
  // (`pendingLiveConfirmId` is always activated AFTER `open`, so Back dismisses overlay first, then sheet!)
  useBackHandler(open, closeModal)
  useBackHandler(Boolean(pendingLiveConfirmId), () => {
    if (!switchingId) {
      setPendingLiveConfirmId(null)
      setActionErr(null)
    }
  })

  const handleSelect = async (acctId: BrokerType) => {
    if (switchingId) return
    setActionErr(null)
    setKillResult(null)
    if (acctId === currentAccountId) {
      forceCloseModal()
      return
    }
    if (isLiveAccount(acctId)) {
      liveConfirmOpenedAtRef.current = performance.now()
      setPendingLiveConfirmId(acctId)
      return
    }
    setSwitchingId(acctId)
    try {
      await onSwitchAccount(acctId, false)
      forceCloseModal()
    } catch (e) {
      setActionErr(`切換帳號失敗：${(e as Error).message}`)
    } finally {
      setSwitchingId(null)
    }
  }

  const handleConfirmLive = async () => {
    if (!pendingLiveConfirmId || switchingId) return
    // P3-7: Ignore rapid double-taps landing on Confirm within 350ms of the overlay appearing
    if (performance.now() - liveConfirmOpenedAtRef.current < LIVE_CONFIRM_COOLDOWN_MS) {
      return
    }
    const targetId = pendingLiveConfirmId
    setActionErr(null)
    setKillResult(null)
    setSwitchingId(targetId)
    try {
      await onSwitchAccount(targetId, true)
      forceCloseModal()
    } catch (e) {
      setActionErr(`進入實盤失敗：${(e as Error).message}`)
    } finally {
      setSwitchingId(null)
    }
  }

  const handleConfirmKillAll = async () => {
    if (killingAll) return
    setKillResult(null)
    setKillingAll(true)
    try {
      const outcome = await onKillAllLive()
      setConfirmKillAll(false)
      if (outcome && !outcome.ok) {
        setKillResult({ ok: false, summary: outcome.summary })
      } else {
        setKillResult({
          ok: true,
          summary: outcome?.summary || '已啟動跨帳號緊急全停（所有券商帳號）',
        })
      }
    } catch (e) {
      setConfirmKillAll(false)
      setKillResult({ ok: false, summary: `跨帳號急停失敗：${(e as Error).message}` })
    } finally {
      setKillingAll(false)
    }
  }

  const renderAccountCard = (acct: AccountSummary) => {
    const st = ACCOUNT_STYLES[acct.account_id] || ACCOUNT_STYLES.paper
    const isSelected = acct.account_id === currentAccountId
    const protection = accountProtection(acct)
    const isBusy = switchingId === acct.account_id
    const isSim = Boolean(acct.is_simulation || isSimAccount(acct.account_id))
    const ccy = acct.currency || accountCurrency(acct.account_id)
    const nwNative =
      acct.net_worth_native != null
        ? acct.net_worth_native
        : acct.net_worth_usd != null
        ? acct.net_worth_usd
        : acct.broker_cash_native ?? acct.broker_cash_usd
    const cashNative =
      acct.broker_cash_native != null ? acct.broker_cash_native : acct.broker_cash_usd

    return (
      <button
        key={acct.account_id}
        type="button"
        disabled={Boolean(switchingId)}
        onClick={() => handleSelect(acct.account_id)}
        className={`w-full rounded-2xl border p-3.5 text-left transition ${
          isSelected
            ? st.borderActive
            : 'border-[#22252C] bg-[#16181D] hover:border-[#363B45] hover:bg-[#1B1E25]'
        } disabled:opacity-60`}
      >
        <div className="flex flex-wrap items-center justify-between gap-2">
          <div className="flex flex-wrap items-center gap-1.5">
            <span className={`h-2.5 w-2.5 rounded-full ${st.dotBg}`} />
            <span className="text-sm font-bold text-white">{acct.label}</span>
            <span className="rounded bg-[#22252C] px-1.5 py-0.5 font-mono-num text-[10px] text-[#B7BDC6]">
              {st.shortCode}
            </span>
            {acct.is_live ? (
              <span className="rounded bg-[#00B578]/15 px-1.5 py-0.5 text-[10px] font-semibold text-[#00B578]">
                計入全域淨值
              </span>
            ) : isSim ? (
              <span className="rounded bg-amber-500/15 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                模擬盤·不計入全域
              </span>
            ) : (
              <span className="rounded bg-[#22252C] px-1.5 py-0.5 text-[10px] text-[#848E9C]">
                不計入全域
              </span>
            )}
            {isSelected && (
              <span className="inline-flex items-center gap-0.5 rounded-full bg-white/12 px-2 py-0.5 text-[10px] font-bold text-white">
                <Check className="h-3 w-3" /> 目前檢視
              </span>
            )}
            {protection === '背景保護中' && (
              <span className="inline-flex items-center gap-1 rounded-full bg-[#00B578]/15 px-2 py-0.5 text-[10px] font-semibold text-[#00B578]">
                <ShieldCheck className="h-3 w-3" /> 背景保護中
              </span>
            )}
            {protection?.startsWith('急停中') && (
              <span className="inline-flex items-center gap-1 rounded-full bg-[#F23645]/20 px-2 py-0.5 text-[10px] font-bold text-[#FF6B77]">
                <ShieldAlert className="h-3 w-3" />{' '}
                {protection}
              </span>
            )}
            {protection === '急停狀態未知' && (
              <span className="inline-flex items-center gap-1 rounded-full bg-amber-500/20 px-2 py-0.5 text-[10px] font-bold text-amber-300">
                <AlertTriangle className="h-3 w-3" /> 急停狀態未知
              </span>
            )}
            {(acct.summary_error ||
              acct.monitor_status === 'error' ||
              acct.monitor_status === 'timeout' ||
              acct.monitor_status === 'stale') && (
              <span
                className="inline-flex items-center gap-1 rounded-full bg-amber-500/20 px-2 py-0.5 text-[10px] font-bold text-amber-300"
                title={orderNotice(acct.summary_error || acct.monitor_last_error, undefined, formatMonitorStatusZh(acct.monitor_status))}
              >
                <AlertTriangle className="h-3 w-3" /> {acct.summary_error ? '帳戶資料讀取異常' : formatMonitorStatusZh(acct.monitor_status)}
              </span>
            )}
          </div>

          <div className="flex items-center gap-2 text-[11px]">
            {acct.connected && (acct.subscribed_count ?? 0) > 0 && (
              <span className="inline-flex items-center gap-1 rounded bg-sky-500/10 px-1.5 py-0.5 font-mono-num text-[10px] text-sky-300">
                <Radio className="h-2.5 w-2.5" />
                訂閱 {acct.subscribed_count}/{acct.subscription_limit || 150}
              </span>
            )}
            {acct.is_paper ? (
              <span className="text-[#00B578]">本機就緒</span>
            ) : acct.connected && acct.broker_healthy === false ? (
              <span
                className="inline-flex items-center gap-1 text-amber-300"
                title="券商連線降級（系統自動重對帳恢復中，暫停新單）"
              >
                <AlertTriangle className="h-3 w-3" />
                連線確認中{acct.broker_account_id ? ` · ${acct.broker_account_id}` : ''}
              </span>
            ) : acct.connected ? (
              <span className="inline-flex items-center gap-1 text-[#00B578]">
                <Activity className="h-3 w-3" />
                已連線{acct.broker_account_id ? ` · ${acct.broker_account_id}` : ''}
              </span>
            ) : acct.has_credentials ? (
              <span className="text-amber-300">已填憑證（待機）</span>
            ) : (
              <span className="text-[#848E9C]">尚未設定憑證</span>
            )}
          </div>
        </div>

        <p className="mt-1 text-[11px] text-[#848E9C]">{st.subtitle}</p>

        {/* Key Isolation Metrics */}
        <div className="mt-2.5 grid grid-cols-4 gap-2 rounded-xl bg-[#0D0F13] px-2.5 py-2 font-mono-num text-[11px]">
          <div>
            <div className="text-[10px] text-[#848E9C]">
              {isSim ? '模擬淨值 / 現金' : '總淨值 / 現金'}
            </div>
            <div className="font-semibold text-white">
              {acct.summary_error
                ? '讀取異常'
                : hideBalance
                ? '••••'
                : fmtMoney(nwNative, ccy, 0)}
            </div>
            <div className="text-[9px] text-[#848E9C]">
              現金{' '}
              {acct.summary_error
                ? '—'
                : hideBalance
                ? '••••'
                : fmtMoney(cashNative, ccy, 0)}
            </div>
          </div>
          <div>
            <div className="text-[10px] text-[#848E9C]">機器人</div>
            <div className="font-semibold text-white">
              {acct.active_bots_count}/{acct.bots_count}
            </div>
          </div>
          <div>
            <div className="text-[10px] text-[#848E9C]">持倉 / 掛單</div>
            <div className="font-semibold text-white">
              {acct.positions_count} / {acct.open_orders_count}
            </div>
          </div>
          <div>
            <div className="text-[10px] text-[#848E9C]">異常對帳</div>
            <div
              className={`font-semibold ${
                acct.needs_review_count > 0 ? 'text-[#F23645]' : 'text-[#848E9C]'
              }`}
            >
              {acct.needs_review_count > 0 ? `${acct.needs_review_count} 異常` : '正常'}
            </div>
          </div>
        </div>

        <div className="mt-1.5 flex items-center justify-between text-[10px] text-[#5E6673]">
          <span className="inline-flex items-center gap-1 font-mono-num">
            <DbIcon className="h-3 w-3" /> 獨立帳本：{acct.db_file}
          </span>
          {isBusy && <span className="text-[#F96A24]">正在切換...</span>}
        </div>
      </button>
    )
  }

  const totalTwdLive =
    globalLiveSummary?.total_net_worth_twd != null
      ? globalLiveSummary.total_net_worth_twd
      : globalLiveSummary?.total_net_worth_usd != null
      ? globalLiveSummary.total_net_worth_usd * liveFxRate
      : null

  return (
    <>
      <button
        type="button"
        onClick={() => setOpen(true)}
        className={`relative inline-flex items-center gap-1.5 rounded-lg border font-bold transition ${
          curStyle.pillBg
        } ${compact ? 'px-2 py-1 text-[11px]' : 'px-2.5 py-1 text-[11px]'}`}
        title="切換獨立交易帳號（美股 USD / 台股 TWD · 模擬與實盤完全隔離）"
      >
        <span
          className={`h-2 w-2 shrink-0 rounded-full ${curStyle.dotBg} ${
            isLiveAccount(currentAccountId) ? 'animate-pulse' : ''
          }`}
        />
        <span className="max-w-[104px] truncate">{displayLabel}</span>
        {curSummary && accountProtection(curSummary)?.startsWith('急停中') && (
          <span
            data-testid="acct-switcher-kill-badge"
            className="rounded bg-[#F23645] px-1 py-0.5 text-[9px] font-bold leading-none text-white"
          >
            急停
          </span>
        )}
        {!compact && (
          <span className="hidden font-mono-num text-[10px] opacity-75 xl:inline">
            {curStyle.shortCode}
          </span>
        )}
        {otherMonitored.length > 0 && (
          <span
            className="inline-flex h-1.5 w-1.5 rounded-full bg-[#00B578]"
            title={`另有 ${otherMonitored.length} 個帳號正在背景保護中`}
          />
        )}
        {otherAlertsCount > 0 && (
          <span className="flex h-4 min-w-4 items-center justify-center rounded-full bg-[#F23645] px-1 font-mono-num text-[9px] font-bold text-white">
            {otherAlertsCount}
          </span>
        )}
        <ChevronDown className="h-3.5 w-3.5 shrink-0 opacity-80" />
      </button>

      {open &&
        typeof document !== 'undefined' &&
        createPortal(
          <div
            className="fixed inset-0 z-[75] flex items-end justify-center bg-black/75 backdrop-blur-sm sm:items-center sm:p-4"
            onClick={closeModal}
          >
            <div
              className="max-h-[90dvh] w-full max-w-2xl overflow-y-auto rounded-t-3xl border border-[#2B2F36] bg-[#121316] shadow-2xl sm:rounded-2xl"
              onClick={(e) => e.stopPropagation()}
            >
              {/* Header */}
              <div className="sticky top-0 z-10 flex items-center justify-between border-b border-[#22252C] bg-[#121316]/95 px-5 py-4 backdrop-blur">
                <div className="flex items-center gap-2">
                  <Layers className="h-4 w-4 text-[#F96A24]" />
                  <div>
                    <h2 className="text-sm font-bold text-white">多帳號隔離切換（美股 USD / 台股 TWD）</h2>
                    <p className="text-[11px] text-[#848E9C]">
                      7 個獨立帳本完全隔離；切換紙上模擬不會中斷美股／台股實盤背景保護與即時訂閱
                    </p>
                  </div>
                </div>
                <button
                  type="button"
                  onClick={closeModal}
                  className="rounded-lg p-1.5 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
                >
                  <X className="h-5 w-5" />
                </button>
              </div>

              <div className="pb-safe space-y-3 p-4">
                {actionErr && (
                  <div
                    role="alert"
                    className="rounded-xl border border-[#F23645]/55 bg-[#2A1216] px-3.5 py-2 text-xs font-semibold text-[#FF8A93]"
                  >
                    ⚠️ {actionErr}
                  </div>
                )}
              {/* Global Live-Only Net Worth Strip (US Live USD + TW Live TWD; strictly excludes all 4 sims) */}
              {globalLiveSummary && (
                <div className="rounded-xl border border-[#00B578]/35 bg-[#0D1714] px-3.5 py-2.5">
                  <GlobalLiveBreakdown
                    summary={globalLiveSummary}
                    fxRate={liveFxRate}
                    hideBalance={hideBalance}
                    open={breakdownOpen}
                    onOpenChange={setBreakdownOpen}
                    currentAccountId={currentAccountId}
                    onSelectAccount={handleSelect}
                    toggleClassName="flex w-full flex-wrap items-center justify-between gap-2 text-left"
                  >
                    <div className="min-w-0 sm:flex-1">
                      <div className="flex flex-wrap items-center gap-1.5 text-xs font-bold text-white">
                        <Wallet className="h-3.5 w-3.5 text-[#F96A24]" />
                        總資金（台股＋美股實盤淨值）
                        <span className="rounded bg-[#00B578]/20 px-1.5 py-0.5 text-[10px] font-semibold text-[#00B578]">
                          僅計實盤·不含模擬盤
                        </span>
                        {globalLiveSummary.balance_unconfirmed && (
                          <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                            餘額待確認
                          </span>
                        )}
                        {globalLiveSummary.valuation_uses_cost_fallback && (
                          <span className="rounded bg-amber-500/15 px-1.5 py-0.5 text-[10px] text-amber-300">
                            含成本估值
                          </span>
                        )}
                        {globalLiveSummary.valuation_stale && (
                          <span className="rounded bg-amber-500/15 px-1.5 py-0.5 text-[10px] text-amber-300">
                            報價非即時
                          </span>
                        )}
                      </div>
                      <div className="mt-0.5 text-[10px] text-[#848E9C]">
                        排除美股／台股 4 個模擬帳號與未啟用帳號
                        {!hideBalance &&
                        globalLiveSummary.us_live_net_worth_usd != null &&
                        globalLiveSummary.tw_live_net_worth_twd != null
                          ? ` · 台股 ${fmtNativeTwd(globalLiveSummary.tw_live_net_worth_twd, 0)} ＋ 美股 ${fmtUsd(globalLiveSummary.us_live_net_worth_usd, 0)}`
                          : ''}
                        {globalLiveSummary.degraded && globalLiveSummary.degraded_reason
                          ? ` · ⚠️ ${globalLiveSummary.degraded_reason}`
                          : ''}
                      </div>
                    </div>
                    <div className="font-mono-num sm:text-right">
                      {globalLiveSummary.total_net_worth_usd === null ? (
                        <div className="text-sm font-bold text-amber-300">讀取異常</div>
                      ) : hideBalance ? (
                        <div className="text-base font-bold text-white">••••••</div>
                      ) : (
                        <>
                          <div className="text-base font-bold text-white">
                            {totalTwdLive != null
                              ? fmtNativeTwd(totalTwdLive, 0)
                              : fmtTwd(globalLiveSummary.total_net_worth_usd, liveFxRate, 0)}
                          </div>
                          <div className="text-[10px] text-[#848E9C]">
                            ≈ {fmtUsd(globalLiveSummary.total_net_worth_usd)}
                          </div>
                        </>
                      )}
                    </div>
                  </GlobalLiveBreakdown>
                </div>
              )}

              {/* Live confirmation guard dialog is rendered as a centered floating overlay below so mobile users never miss it off-screen */}

              {/* Taiwan Stock Accounts Group */}
              {twAccounts.length > 0 && (
                <div className="space-y-2">
                  <div className="flex items-center justify-between px-1">
                    <span className="text-[11px] font-bold tracking-wide text-amber-300">
                      🇹🇼 台股現股帳號（TWD · 全介面以「股」操作 · 整股＋零股一次送齊）
                    </span>
                    <span className="text-[10px] text-[#848E9C]">08:30 起掛單 · 09:00–13:30 台北時間</span>
                  </div>
                  <div className="space-y-2">{twAccounts.map(renderAccountCard)}</div>
                </div>
              )}

              {/* US Stock Accounts Group */}
              {usAccounts.length > 0 && (
                <div className="space-y-2 pt-1">
                  <div className="flex items-center justify-between px-1">
                    <span className="text-[11px] font-bold tracking-wide text-sky-300">
                      🇺🇸 美股帳號（USD · 永豐複委託／IBKR）
                    </span>
                    <span className="text-[10px] text-[#848E9C]">美東正規盤 RTH</span>
                  </div>
                  <div className="space-y-2">{usAccounts.map(renderAccountCard)}</div>
                </div>
              )}

              {/* Emergency Cross-Account Kill All Live */}
              <div className="space-y-2 rounded-xl border border-[#F23645]/30 bg-[#1B1215] p-3">
                {!confirmKillAll ? (
                  <div className="flex flex-wrap items-center justify-between gap-2">
                    <div className="text-[11px] text-[#EAECEF]/85">
                      <strong className="text-[#FF6B77]">跨帳號總急停：</strong>
                      同時鎖定所有非紙上券商帳號（美股／台股永豐實盤、模擬與 IBKR）並撤銷所有在途委託
                    </div>
                    <button
                      type="button"
                      onClick={() => {
                        setKillResult(null)
                        setConfirmKillAll(true)
                      }}
                      className="inline-flex items-center gap-1 rounded-lg border border-[#F23645]/50 bg-[#F23645]/15 px-3 py-1.5 text-[11px] font-bold text-[#FF6B77] hover:bg-[#F23645]/25"
                    >
                      <ShieldAlert className="h-3.5 w-3.5" /> 一鍵全停券商帳號
                    </button>
                  </div>
                ) : (
                  <div className="flex flex-wrap items-center justify-between gap-2">
                    <span className="text-xs font-bold text-[#FF8A93]">
                      確定立即急停並撤銷所有美股／台股永豐實盤、模擬與 IBKR 在途掛單？
                    </span>
                    <div className="flex items-center gap-1.5">
                      <button
                        type="button"
                        disabled={killingAll}
                        onClick={handleConfirmKillAll}
                        className="rounded-lg bg-[#F23645] px-3 py-1.5 text-[11px] font-bold text-white hover:bg-[#FF4D5C] disabled:opacity-50"
                      >
                        {killingAll ? '急停撤單中...' : '確認立即全停'}
                      </button>
                      <button
                        type="button"
                        onClick={() => setConfirmKillAll(false)}
                        className="rounded-lg bg-[#22252C] px-2.5 py-1.5 text-[11px] text-[#B7BDC6]"
                      >
                        取消
                      </button>
                    </div>
                  </div>
                )}
                {killResult && (
                  <div
                    ref={killResultRef}
                    role={killResult.ok ? 'status' : 'alert'}
                    className={`rounded-lg border px-3 py-2 text-[11px] font-semibold leading-relaxed ${
                      killResult.ok
                        ? 'border-[#00B578]/50 bg-[#0D1E18] text-[#4ADEB0]'
                        : 'border-[#F23645]/60 bg-[#2E1117] text-[#FF8A93]'
                    }`}
                  >
                    {killResult.ok ? '✓ ' : '⚠️ '}
                    {killResult.summary}
                  </div>
                )}
              </div>
            </div>
          </div>

          {/* Centered Floating Live Account Confirmation Overlay (portaled above mobile bottom nav & sticky headers!) */}
          {pendingLiveConfirmId && (
            <div
              role="dialog"
              aria-modal="true"
              className="fixed inset-0 z-[85] flex items-center justify-center bg-black/80 p-4 backdrop-blur-sm"
              onClick={(e) => {
                e.stopPropagation()
                if (!switchingId) {
                  setPendingLiveConfirmId(null)
                  setActionErr(null)
                }
              }}
            >
              <div
                className="w-full max-w-md rounded-2xl border border-[#F23645]/65 bg-[#1B0E11] p-5 shadow-2xl"
                onClick={(e) => e.stopPropagation()}
              >
                <div className="flex items-start gap-2.5">
                  <AlertTriangle className="mt-0.5 h-5 w-5 shrink-0 text-[#FF6B77]" />
                  <div className="space-y-2.5 text-xs">
                    <div className="text-sm font-bold text-[#FF8A93]">
                      {pendingLiveConfirmId === 'shioaji_tw_live'
                        ? '確認切換至「永豐台股實盤（真實資金證券 S 帳戶）」？'
                        : '確認切換至「永豐美股實盤（真實資金複委託 H 帳戶）」？'}
                    </div>
                    {actionErr && (
                      <div className="rounded-lg border border-[#F23645]/50 bg-[#3B0D14] px-2.5 py-1.5 text-[11px] text-[#FFD5D8]">
                        ⚠️ {actionErr}
                      </div>
                    )}
                    <ul className="list-disc space-y-1.5 pl-4 text-[11px] leading-relaxed text-[#EAECEF]/90">
                      <li>
                        實盤使用獨立資料庫（
                        <span className="font-mono-num">
                          grid_trader_{pendingLiveConfirmId}.db
                        </span>
                        ）與獨立加密憑證，不會帶入任何紙上模擬機器人或調價。
                      </li>
                      <li>
                        原本在模擬盤建立的測試機器人會完整保留在模擬帳號，無需清空。
                      </li>
                      <li>
                        {pendingLiveConfirmId === 'shioaji_tw_live'
                          ? '進入台股實盤後送出的所有網格／手動／自組 ETF 委託皆會直接傳送至永豐證券台股（整股與零股餘數一次送齊，08:30 起 ROD 掛單）。'
                          : '進入美股實盤後送出的所有網格／手動／自組 ETF 委託皆會直接傳送至永豐證券美股複委託。'}
                      </li>
                    </ul>
                    <div className="flex items-center gap-2 pt-2">
                      <button
                        ref={liveCancelBtnRef}
                        type="button"
                        disabled={switchingId === pendingLiveConfirmId}
                        onClick={() => {
                          setPendingLiveConfirmId(null)
                          setActionErr(null)
                        }}
                        className="min-h-[42px] flex-1 rounded-xl border border-[#3B3F48] bg-[#1B1D22] px-3 py-2 text-xs font-semibold text-[#EAECEF] hover:bg-[#262932] focus:outline-none focus:ring-2 focus:ring-white/30 disabled:opacity-50"
                      >
                        取消
                      </button>
                      <button
                        type="button"
                        disabled={switchingId === pendingLiveConfirmId}
                        onClick={handleConfirmLive}
                        className="min-h-[42px] flex-1 rounded-xl bg-[#F23645] px-3.5 py-2 text-xs font-bold text-white hover:bg-[#FF4D5C] disabled:opacity-50"
                      >
                        {switchingId === pendingLiveConfirmId
                          ? '切換中...'
                          : pendingLiveConfirmId === 'shioaji_tw_live'
                          ? '確認進入台股實盤'
                          : '確認進入美股實盤'}
                      </button>
                    </div>
                  </div>
                </div>
              </div>
            </div>
          )}
        </div>,
          document.body
        )}
    </>
  )
}
