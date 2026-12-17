import { useEffect, useMemo, useRef, useState } from 'react'
import {
  ArrowLeftRight,
  Bot,
  ChevronRight,
  Eye,
  EyeOff,
  Landmark,
  Megaphone,
  RefreshCw,
  Search,
  Settings,
  Shield,
  Trash2,
  Wallet,
} from 'lucide-react'
import { api } from '../api'
import type {
  AccountSummary,
  BrokerType,
  ColorScheme,
  DashboardSnapshot,
  GlobalLiveSummary,
  PositionProtectionPlan,
  WatchlistItem,
} from '../types'
import {
  accountCurrency,
  fmtAltMoney,
  fmtMoney,
  fmtNativeTwd,
  fmtPrice,
  fmtSignedMoney,
  fmtSignedPct,
  fmtUsd,
  getMarketColors,
  isLiveAccount as checkLiveAccount,
  isSimAccount as checkSimAccount,
  isTwAccount,
} from '../utils/format'
import { stockSymbolsOfBots } from '../utils/botInstrument'
import { reconciliationPending, type DashboardRefresh } from '../utils/reconcileStatus'
import { orderNotice } from '../utils/orderNotice'
import {
  isTwT0UnconfirmedError,
  resolveEffectiveFreeCash,
  resolveVerifiedBrokerNetCash,
  shouldShowTwT0ConfirmAction,
} from '../utils/cashDisplay'
import { useAppDialog } from './AppDialogProvider'
import { AccountSwitcher } from './AccountSwitcher'
import { GlobalLiveBreakdown, useConfirmedLiveSwitch } from './GlobalLiveBreakdown'
import { summarizeProtectionPlan } from './PositionProtectionModal'
import { Sparkline } from './Sparkline'

interface MobileHomeViewProps {
  dashboard: DashboardSnapshot
  globalLiveSummary?: GlobalLiveSummary | null
  hideBalance: boolean
  onToggleHideBalance: () => void
  watchlist: WatchlistItem[]
  positionProtections?: Record<string, PositionProtectionPlan>
  colorScheme: ColorScheme
  accounts: AccountSummary[]
  currentAccountId: BrokerType
  currentAccountLabel: string
  onSwitchAccount: (accountId: BrokerType, confirmLiveSwitch?: boolean) => Promise<void>
  onKillAllLive: () => Promise<{ ok: boolean; summary: string } | void>
  killSwitch?: boolean
  killBusy?: boolean
  onToggleKillSwitch?: () => void
  onOpenTrade: (symbol: string, mode: 'bot' | 'spot', customEtfId?: string | null) => void
  onOpenProtection?: (symbol: string) => void
  onOpenScreener?: () => void
  onGoBots: () => void
  onGoCustomETF: () => void
  onDeleteCustomEtf?: (etfId: string) => Promise<boolean>
  deletingCustomEtfId?: string | null
  onGoWallet: () => void
  onOpenSettings: () => void
  onRefresh?: DashboardRefresh
  onNotify: (msg: string) => void
}

export function MobileHomeView({
  dashboard,
  globalLiveSummary,
  hideBalance,
  onToggleHideBalance,
  watchlist,
  positionProtections = {},
  colorScheme,
  accounts,
  currentAccountId,
  currentAccountLabel,
  onSwitchAccount,
  onKillAllLive,
  killSwitch = false,
  killBusy = false,
  onToggleKillSwitch,
  onOpenTrade,
  onOpenProtection,
  onOpenScreener,
  onGoBots,
  onGoCustomETF,
  onDeleteCustomEtf,
  deletingCustomEtfId = null,
  onGoWallet,
  onOpenSettings,
  onRefresh,
  onNotify,
}: MobileHomeViewProps) {
  const colors = getMarketColors(colorScheme)
  const { summary, pools } = dashboard
  const fxRate = summary.usd_twd_rate || 32.5
  const isTw = isTwAccount(currentAccountId)
  const ccy = dashboard.account?.currency || accountCurrency(currentAccountId)
  const isSimAccount = Boolean(dashboard.account?.is_simulation || checkSimAccount(currentAccountId))
  const isLiveAccount = Boolean(dashboard.account?.is_live || checkLiveAccount(currentAccountId))
  const liveSummary = dashboard.global_live_summary ?? globalLiveSummary ?? null
  const liveFxRate = liveSummary?.usd_twd_rate || fxRate
  const liveNetWorthUsd =
    liveSummary !== null
      ? liveSummary.total_net_worth_usd
      : isLiveAccount
      ? isTw
        ? summary.total_net_worth_usd / liveFxRate
        : summary.total_net_worth_usd
      : null
  const liveNetWorthTwd =
    liveSummary?.total_net_worth_twd != null
      ? liveSummary.total_net_worth_twd
      : liveNetWorthUsd !== null
      ? liveNetWorthUsd * liveFxRate
      : null

  const [displayCcy, setDisplayCcy] = useState<'USD' | 'TWD'>(isTw ? 'TWD' : 'USD')
  const [breakdownOpen, setBreakdownOpen] = useState(false)
  const confirmLiveSwitch = useConfirmedLiveSwitch(onSwitchAccount)
  const [searchText, setSearchText] = useState('')
  const [searchOpen, setSearchOpen] = useState(false)
  const [syncingBank, setSyncingBank] = useState(false)
  const searchWrapRef = useRef<HTMLDivElement | null>(null)

  const dialog = useAppDialog()
  const reconCash = dashboard.reconciliation?.cash
  const pending = reconciliationPending(dashboard.reconciliation)
  const liveBankCash = resolveVerifiedBrokerNetCash(reconCash, dashboard.reconciliation)
  const effectiveFreeCash = resolveEffectiveFreeCash({
    brokerCashUsd: summary.available_broker_cash_usd,
    stagedBuyReservedUsd: summary.staged_buy_reserved_usd ?? 0,
    effectiveFreeCashUsd: dashboard.anti_default_guard?.effective_free_cash_usd ?? summary.free_unencumbered_cash_usd,
    cashBlockActive: Boolean(dashboard.anti_default_guard?.cash_block_active),
  })

  const handleSyncBankCash = async (confirmTwT0Settled = false) => {
    if (syncingBank) return
    if (confirmTwT0Settled) {
      const t0Amt = reconCash?.tw_t0_pending_amount_twd
      const t0Side = reconCash?.tw_t0_pending_side
      const sideAction = t0Side === 'recv' ? '應收交割款已實際入帳' : '應付交割款已實際扣款'
      const amtLine =
        t0Amt && t0Amt > 0 ? `今日待確認交割金額：${fmtNativeTwd(t0Amt, 0)}（${t0Side === 'recv' ? '賣出應收' : '買進應付'}）\n\n` : ''
      const ok = await dialog.confirm({
        title: `確認今日台股交割${t0Side === 'recv' ? '已入帳' : '已扣款'}`,
        message: `${amtLine}請先打開永豐銀行／大戶投 App 確認今日${sideAction}完成，再點確認，系統將立即同步最新餘額。`,
        confirmText: `我已確認${t0Side === 'recv' ? '已入帳' : '已扣款'}，立即同步`,
        tone: 'warning',
      })
      if (!ok) return
    }
    setSyncingBank(true)
    let triggerT0Prompt = false
    try {
      const res = await api.syncBrokerBalance(currentAccountId, confirmTwT0Settled)
      await onRefresh?.(res.reconciliation ?? null)
      onNotify(res.message || '已同步永豐銀行交割戶餘額')
    } catch (e) {
      const msg = orderNotice(e)
      await onRefresh?.(null).catch(() => {})
      if (!confirmTwT0Settled && isTw && isTwT0UnconfirmedError(msg)) {
        triggerT0Prompt = true
      } else {
        onNotify(`同步永豐銀行餘額失敗：${msg}`)
      }
    } finally {
      setSyncingBank(false)
    }
    if (triggerT0Prompt) {
      await handleSyncBankCash(true)
    }
  }

  useEffect(() => {
    if (!searchOpen) return
    const handleOutside = (e: MouseEvent) => {
      if (searchWrapRef.current && !searchWrapRef.current.contains(e.target as Node)) {
        setSearchOpen(false)
      }
    }
    document.addEventListener('mousedown', handleOutside)
    return () => document.removeEventListener('mousedown', handleOutside)
  }, [searchOpen])

  const shortLabels: Record<string, string> = {
    SMH: '半導體 AI 算力',
    GRID: 'AI 智慧電網',
    QQQM: '納斯達克 100',
    TSLA: '特斯拉核心股',
    SPCX: 'SpaceX 航太',
    ITA: '國防航太軍工',
    PAVE: '美國本土基建',
    CIBR: '網路資安國安',
    '2330': '台積電晶圓龍頭',
    '0050': '台灣 50 指數',
    '0056': '元大高股息',
    '00878': '國泰永續高股息',
  }

  const regularWatchlist = useMemo(
    () => watchlist.filter((w) => !w.is_custom_etf && w.category !== 'custom_etf'),
    [watchlist]
  )
  const customEtfCards = watchlist.filter((w) => Boolean(w.is_custom_etf && w.custom_etf_id))
  const allEtfs = dashboard.custom_etfs || []
  const hotSymbols = isTw ? ['2330', '0050', '0056', '00878'] : ['SMH', 'GRID', 'QQQM', 'TSLA']
  const hotCards = useMemo(() => {
    const picked: WatchlistItem[] = []
    const seen = new Set<string>()
    for (const s of hotSymbols) {
      const m = regularWatchlist.find((w) => w.symbol === s)
      if (m && !seen.has(m.symbol)) {
        picked.push(m)
        seen.add(m.symbol)
      }
    }
    for (const w of regularWatchlist) {
      if (picked.length >= 6) break
      if (!seen.has(w.symbol)) {
        picked.push(w)
        seen.add(w.symbol)
      }
    }
    return picked
  }, [regularWatchlist, hotSymbols])

  const cleanSearchRaw = searchText.trim().toUpperCase()
  const cleanSearchToken = cleanSearchRaw.startsWith('$')
    ? cleanSearchRaw.slice(1).trim()
    : cleanSearchRaw
  const searchQueryLow = cleanSearchToken.toLowerCase()
  const isValidMarketStockToken = (tok: string) =>
    isTw ? /^\d{4,6}[A-Z]?$/.test(tok) : /^[A-Z][A-Z0-9.-]{0,9}$/.test(tok)

  const protectedRealStocks = useMemo(() => {
    const s = new Set<string>()
    for (const w of regularWatchlist) s.add(w.symbol.toUpperCase())
    for (const e of allEtfs) {
      for (const c of e.constituents || []) s.add(c.symbol.toUpperCase())
    }
    for (const sym of stockSymbolsOfBots(dashboard.bots || [])) s.add(sym)
    for (const m of dashboard.manual_positions || []) {
      if (m.symbol) s.add(m.symbol.toUpperCase())
    }
    return s
  }, [regularWatchlist, allEtfs, dashboard.bots, dashboard.manual_positions])
  const isProtectedRealStock = (tok: string) =>
    protectedRealStocks.has(tok) || (isTw && /^\d{4,6}[A-Z]?$/.test(tok))

  const dropdownEtfs = searchQueryLow
    ? allEtfs.filter(
        (e) =>
          e.ticker.toLowerCase().includes(searchQueryLow) ||
          e.name.toLowerCase().includes(searchQueryLow) ||
          (e.theme_label || '').toLowerCase().includes(searchQueryLow)
      )
    : cleanSearchRaw.startsWith('$')
    ? allEtfs
    : []
  const dropdownStocks = searchQueryLow
    ? regularWatchlist.filter(
        (w) =>
          w.symbol.toLowerCase().includes(searchQueryLow) ||
          w.name_zh.toLowerCase().includes(searchQueryLow) ||
          w.theme.toLowerCase().includes(searchQueryLow)
      )
    : []

  const handleSearchSubmit = () => {
    const raw = searchText.trim().toUpperCase()
    if (!raw) return
    const explicitEtf = raw.startsWith('$')
    const clean = explicitEtf ? raw.slice(1).trim() : raw
    if (!clean) return
    const qLow = clean.toLowerCase()
    const matchedEtfs = allEtfs.filter(
      (e) =>
        e.ticker.toLowerCase().includes(qLow) ||
        e.name.toLowerCase().includes(qLow) ||
        (e.theme_label || '').toLowerCase().includes(qLow)
    )
    const matchedStocks = regularWatchlist.filter(
      (w) =>
        w.symbol.toLowerCase().includes(qLow) ||
        w.name_zh.toLowerCase().includes(qLow) ||
        w.theme.toLowerCase().includes(qLow)
    )
    const exactEtfByTicker = allEtfs.find((e) => e.ticker.toUpperCase() === clean)
    const exactEtfByName = allEtfs.find((e) => e.name.trim().toUpperCase() === clean)

    // 1) Explicit `$TICKER` always targets Custom ETFs
    if (explicitEtf) {
      const target =
        exactEtfByTicker || exactEtfByName || (matchedEtfs.length === 1 ? matchedEtfs[0] : null)
      if (target) {
        setSearchText('')
        setSearchOpen(false)
        onOpenTrade(target.ticker, 'spot', target.id)
      } else if (matchedEtfs.length > 1) {
        setSearchOpen(true)
        onNotify(`找到 ${matchedEtfs.length} 檔符合「${raw}」的自組 ETF，請從下方清單點選`)
      } else {
        onNotify(`找不到符合「${raw}」的自組 ETF`)
      }
      return
    }

    // 2) Exact Custom ETF ticker or name wins unless it collides with a protected real stock
    if (exactEtfByTicker && !isProtectedRealStock(clean)) {
      setSearchText('')
      setSearchOpen(false)
      onOpenTrade(exactEtfByTicker.ticker, 'spot', exactEtfByTicker.id)
      return
    }
    if (exactEtfByName && !isProtectedRealStock(clean)) {
      setSearchText('')
      setSearchOpen(false)
      onOpenTrade(exactEtfByName.ticker, 'spot', exactEtfByName.id)
      return
    }

    // 3) Valid stock ticker for this market
    if (isValidMarketStockToken(clean)) {
      setSearchText('')
      setSearchOpen(false)
      onOpenTrade(clean, 'spot')
      return
    }

    // 4) Non-stock-token query (e.g. Chinese partial name)
    if (matchedEtfs.length === 1 && matchedStocks.length === 0) {
      setSearchText('')
      setSearchOpen(false)
      onOpenTrade(matchedEtfs[0].ticker, 'spot', matchedEtfs[0].id)
      return
    }
    if (matchedStocks.length === 1 && matchedEtfs.length === 0) {
      setSearchText('')
      setSearchOpen(false)
      onOpenTrade(matchedStocks[0].symbol, 'spot')
      return
    }
    const totalMatches = matchedEtfs.length + matchedStocks.length
    if (totalMatches > 1) {
      setSearchOpen(true)
      onNotify(`找到 ${totalMatches} 筆符合「${clean}」的標的，請從下方清單點選`)
      return
    }
    onNotify(
      isTw
        ? `「${clean}」非有效台股代號；請輸入台股數字代號，或從下拉清單點選自組 ETF`
        : `「${clean}」非有效美股代號；請輸入英數代號，或從下拉清單點選自組 ETF`
    )
  }

  const breakdownProps = {
    fxRate: liveFxRate,
    hideBalance,
    open: breakdownOpen,
    onOpenChange: setBreakdownOpen,
    currentAccountId,
    onSelectAccount: confirmLiveSwitch,
  }

  const totalAssets = Math.max(summary.total_net_worth_usd, 1)
  const nonCoreManualMv = (dashboard.manual_positions || [])
    .filter((m) => m.symbol !== 'TSLA' && m.symbol !== 'SPCX')
    .reduce((acc, m) => acc + (m.market_value_usd || 0), 0)
  const gridPct = Math.round(
    ((summary.wide_grid_market_value_usd + pools.broker_cash_usd + pools.sgov_parked_usd) /
      totalAssets) *
      100
  )
  const emergencyPct = Math.round(
    ((pools.emergency_cash_usd + pools.skimmed_cash_pool_usd) / totalAssets) * 100
  )
  const corePct = Math.round(((summary.core_stock_market_value_usd + nonCoreManualMv) / totalAssets) * 100)
  const customEtfPct = Math.round(((summary.custom_etfs_market_value_usd ?? 0) / totalAssets) * 100)

  return (
    <div className="space-y-4 px-3.5 pb-4 pt-2.5">
      {/* Top Bar: Exact Image 4 Pill Search + Account Switcher + Bell + Settings */}
      <div ref={searchWrapRef} className="relative">
        <div className="flex items-center gap-2">
          <img src="/icon.svg" alt="GridTrader" className="h-7 w-7 shrink-0 rounded-full" />
          <AccountSwitcher
            compact
            currentAccountId={currentAccountId}
            currentLabel={currentAccountLabel}
            accounts={accounts}
            globalLiveSummary={liveSummary}
            fxRate={liveFxRate}
            hideBalance={hideBalance}
            onSwitchAccount={onSwitchAccount}
            onKillAllLive={onKillAllLive}
          />
          <div className="relative min-w-0 flex-1">
            <Search className="pointer-events-none absolute left-2.5 top-1/2 h-3.5 w-3.5 -translate-y-1/2 text-[#848E9C]" />
            <input
              type="text"
              value={searchText}
              onFocus={() => setSearchOpen(true)}
              onChange={(e) => {
                setSearchText(e.target.value.toUpperCase())
                setSearchOpen(true)
              }}
              onKeyDown={(e) => {
                if (e.key === 'Enter') handleSearchSubmit()
                if (e.key === 'Escape') setSearchOpen(false)
              }}
              placeholder={isTw ? '搜尋台股 / 自組ETF' : '搜尋美股 / 自組ETF'}
              className="w-full rounded-full border border-[#F96A24]/50 bg-[#121316] py-1.5 pl-8 pr-2.5 text-xs text-white placeholder:text-[#5E6673] focus:border-[#F96A24] focus:outline-none"
            />
          </div>
          {onToggleKillSwitch && (
            <button
              type="button"
              disabled={killBusy}
              onClick={onToggleKillSwitch}
              data-testid="mobile-home-kill-btn"
              className={`shrink-0 rounded-lg px-2 py-1 text-[11px] font-bold disabled:opacity-50 ${
                killSwitch
                  ? 'bg-[#F23645] text-white'
                  : 'bg-[#1B1D22] text-[#848E9C]'
              }`}
            >
              {killBusy ? '處理中' : killSwitch ? '急停中' : '急停'}
            </button>
          )}
          <button
            type="button"
            onClick={onOpenSettings}
            className="shrink-0 rounded-full p-1.5 text-[#EAECEF] hover:bg-[#1B1D22]"
            title="設定"
          >
            <Settings className="h-4.5 w-4.5" />
          </button>
        </div>

        {/* Mobile Search Suggestions Dropdown (Custom ETFs + Direct Stock Escape Hatch + Catalog Stocks) */}
        {searchOpen && cleanSearchRaw.length > 0 && (
          <div className="absolute left-0 right-0 top-full z-40 mt-1.5 max-h-72 space-y-0.5 overflow-y-auto rounded-xl border border-[#2B2F36] bg-[#16181D] p-2 shadow-2xl">
            {cleanSearchToken &&
              !cleanSearchRaw.startsWith('$') &&
              isValidMarketStockToken(cleanSearchToken) &&
              !regularWatchlist.some((w) => w.symbol === cleanSearchToken) && (
                <button
                  type="button"
                  onClick={() => {
                    setSearchText('')
                    setSearchOpen(false)
                    onOpenTrade(cleanSearchToken, 'spot')
                  }}
                  className="mb-1 flex w-full items-center justify-between rounded-lg border border-[#F96A24]/35 bg-[#F96A24]/10 px-2.5 py-1.5 text-xs font-semibold text-[#F96A24] hover:bg-[#F96A24]/20"
                >
                  <span>直接前往個股 {cleanSearchToken}</span>
                  <span className="text-[10px]">看K線 / 下單 →</span>
                </button>
              )}
            {dropdownEtfs.length > 0 && (
              <>
                <div className="px-2 pb-0.5 pt-0.5 text-[10px] font-semibold text-violet-300">
                  我的自組 ETF ({dropdownEtfs.length})
                </div>
                {dropdownEtfs.map((etf) => {
                  const etfReady = etf.nav_verified !== false
                  return (
                    <button
                      key={`m-etf:${etf.id}`}
                      type="button"
                      onClick={() => {
                        setSearchText('')
                        setSearchOpen(false)
                        onOpenTrade(etf.ticker, 'spot', etf.id)
                      }}
                      className="flex w-full items-center justify-between rounded-lg px-2 py-1.5 text-xs text-[#EAECEF] hover:bg-[#1B1D22]"
                    >
                      <div className="min-w-0 truncate text-left">
                        <span className="font-mono-num font-bold text-white">{etf.ticker}</span>
                        <span className="ml-1.5 rounded bg-violet-500/20 px-1 py-0.5 text-[9px] text-violet-300">
                          自組ETF
                        </span>
                        <span className="ml-1.5 text-[10px] text-[#848E9C]">
                          {etf.name.slice(0, 12)}
                        </span>
                      </div>
                      <div className="shrink-0 font-mono-num text-right">
                        {!etfReady ? (
                          <span className="text-amber-300">—</span>
                        ) : (
                          <>
                            <span className="text-[11px]">NAV {etf.virtual_nav.toFixed(2)}</span>
                            <span className={`ml-1.5 text-[10px] ${colors.pnlText(etf.day_change_pct)}`}>
                              {fmtSignedPct(etf.day_change_pct, 1)}
                            </span>
                          </>
                        )}
                      </div>
                    </button>
                  )
                })}
              </>
            )}
            {dropdownStocks.length > 0 && (
              <>
                <div className="px-2 pb-0.5 pt-1 text-[10px] font-semibold text-[#848E9C]">
                  {isTw ? '台股精選清單' : '美股精選清單'}
                </div>
                {dropdownStocks.slice(0, 8).map((w) => (
                  <button
                    key={`m-stk:${w.symbol}`}
                    type="button"
                    onClick={() => {
                      setSearchText('')
                      setSearchOpen(false)
                      onOpenTrade(w.symbol, 'spot')
                    }}
                    className="flex w-full items-center justify-between rounded-lg px-2 py-1.5 text-xs text-[#EAECEF] hover:bg-[#1B1D22]"
                  >
                    <div className="min-w-0 truncate text-left">
                      <span className="font-mono-num font-bold text-white">{w.symbol}</span>
                      <span className="ml-1.5 text-[10px] text-[#848E9C]">
                        {w.name_zh || w.theme}
                      </span>
                    </div>
                    <div className="shrink-0 font-mono-num text-right">
                      {!dashboard.account?.is_paper &&
                      (w.quote_unavailable || w.source === 'snapshot') ? (
                        <span className="text-amber-300">—</span>
                      ) : (
                        <>
                          <span>{fmtPrice(w.price, ccy)}</span>
                          <span className={`ml-1.5 text-[10px] ${colors.pnlText(w.change_pct)}`}>
                            {fmtSignedPct(w.change_pct, 1)}
                          </span>
                        </>
                      )}
                    </div>
                  </button>
                ))}
              </>
            )}
            {dropdownEtfs.length === 0 &&
              dropdownStocks.length === 0 &&
              (!cleanSearchToken ||
                cleanSearchRaw.startsWith('$') ||
                !isValidMarketStockToken(cleanSearchToken)) && (
                <div className="px-2 py-2 text-center text-[11px] text-[#848E9C]">
                  找不到符合「{cleanSearchRaw}」的標的
                </div>
              )}
          </div>
        )}
      </div>

      {/* Centered Hero Asset Block (Exact Image 4 Aesthetic!) */}
      <div className="flex flex-col items-center py-3 text-center">
        <div className="flex items-center gap-2">
          <button
            type="button"
            onClick={onToggleHideBalance}
            className="text-[#848E9C] hover:text-white"
          >
            {hideBalance ? <EyeOff className="h-4 w-4" /> : <Eye className="h-4 w-4" />}
          </button>
          <span className="text-xs text-[#848E9C]">
            {isLiveAccount
              ? '總資金（台股＋美股實盤淨值）'
              : isSimAccount
              ? `${currentAccountLabel} 虛擬淨值（不計入全域）`
              : `${currentAccountLabel} 帳本淨值（未計入全域）`}
          </span>
          <button
            type="button"
            onClick={() => setDisplayCcy((c) => (c === 'USD' ? 'TWD' : 'USD'))}
            className="rounded-full border border-[#2B2F36] bg-[#16181D] px-2 py-0.5 font-mono-num text-[10px] font-semibold text-[#EAECEF]"
          >
            {displayCcy === 'USD' ? 'USD ⇄ NT$' : 'NT$ ⇄ USD'}
          </button>
        </div>

        <GlobalLiveBreakdown
          summary={isLiveAccount ? liveSummary : null}
          {...breakdownProps}
          toggleClassName="mx-auto flex max-w-full flex-col items-center"
        >
          <div className="mt-2 font-mono-num text-4xl font-bold tracking-tight text-white">
            {hideBalance
              ? '••••••••'
              : isLiveAccount && liveSummary?.degraded && liveNetWorthUsd === null
              ? '實盤讀取異常'
              : isLiveAccount && liveNetWorthUsd !== null
              ? displayCcy === 'USD'
                ? fmtUsd(liveNetWorthUsd)
                : fmtNativeTwd(liveNetWorthTwd ?? liveNetWorthUsd * liveFxRate, 0)
              : displayCcy === ccy
              ? fmtMoney(summary.total_net_worth_usd, ccy)
              : fmtAltMoney(summary.total_net_worth_usd, ccy, fxRate)}
          </div>
          <div className="my-1 font-mono-num text-xs text-[#848E9C]">
            {hideBalance
              ? '已隱藏折算金額'
              : isLiveAccount && liveSummary?.degraded && liveNetWorthUsd === null
              ? liveSummary.degraded_reason || '無法讀取實盤帳本'
              : isLiveAccount && liveNetWorthUsd !== null
              ? displayCcy === 'USD'
                ? `≈ ${fmtNativeTwd(liveNetWorthTwd ?? liveNetWorthUsd * liveFxRate, 0)}（匯率 ${liveFxRate.toFixed(2)}）`
                : `≈ ${fmtUsd(liveNetWorthUsd)}（匯率 ${liveFxRate.toFixed(2)}）`
              : displayCcy === ccy
              ? `≈ ${fmtAltMoney(summary.total_net_worth_usd, ccy, fxRate)}（匯率 ${fxRate.toFixed(2)}）`
              : `≈ ${fmtMoney(summary.total_net_worth_usd, ccy)}`}
          </div>
          {isLiveAccount &&
            !hideBalance &&
            liveSummary?.tw_live_net_worth_twd != null &&
            liveSummary?.us_live_net_worth_usd != null && (
              <div className="font-mono-num text-[11px] text-[#00B578]">
                台股 {fmtNativeTwd(liveSummary.tw_live_net_worth_twd, 0)} ＋ 美股{' '}
                {fmtUsd(liveSummary.us_live_net_worth_usd, 0)}
              </div>
            )}
        </GlobalLiveBreakdown>

        {isLiveAccount && liveSummary && (liveSummary.degraded || liveSummary.balance_unconfirmed || liveSummary.valuation_uses_cost_fallback || liveSummary.valuation_stale) && (
          <div className="mt-1.5 flex flex-wrap items-center justify-center gap-1 text-[10px]">
            {liveSummary.balance_unconfirmed && (
              <span className="rounded bg-amber-500/20 px-1.5 py-0.5 font-semibold text-amber-300">
                實盤餘額待確認
              </span>
            )}
            {liveSummary.valuation_uses_cost_fallback && (
              <span className="rounded bg-amber-500/15 px-1.5 py-0.5 text-amber-300">
                含成本估值
              </span>
            )}
            {liveSummary.valuation_stale && (
              <span className="rounded bg-amber-500/15 px-1.5 py-0.5 text-amber-300">
                報價非即時
              </span>
            )}
            {liveSummary.degraded && liveNetWorthUsd !== null && liveSummary.degraded_reason && (
              <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-amber-300">
                ⚠️ {orderNotice(liveSummary.degraded_reason)}
              </span>
            )}
          </div>
        )}

        {isLiveAccount && (
          <div className="mt-2 flex flex-wrap items-center justify-center gap-1.5">
            {dashboard.broker.connected && dashboard.broker.degraded ? (
              <button
                type="button"
                onClick={onOpenSettings}
                className="inline-flex items-center gap-1.5 rounded-full border border-amber-500/45 bg-amber-500/12 px-3 py-1 text-[11px] font-semibold text-amber-200 hover:bg-amber-500/20"
              >
                ⚠️ 券商連線確認中（自動重對帳中，暫停新單）
              </button>
            ) : dashboard.broker.connected ? (
              <>
                <button
                  type="button"
                  disabled={syncingBank}
                  onClick={() => void handleSyncBankCash(false)}
                  className={`inline-flex items-center gap-1.5 rounded-full border px-3 py-1 font-mono-num text-[11px] disabled:opacity-50 ${pending
                    ? 'border-amber-500/45 bg-amber-500/12 text-amber-200 hover:bg-amber-500/20'
                    : 'border-[#00B578]/40 bg-[#00B578]/12 text-[#00B578] hover:bg-[#00B578]/20'}`}
                >
                  <RefreshCw className={`h-3 w-3 ${syncingBank ? 'animate-spin' : ''}`} />
                  {syncingBank
                    ? '同步永豐銀行中...'
                    : liveBankCash != null
                    ? `券商交割淨總額 ${hideBalance ? '••••' : fmtMoney(liveBankCash, ccy)} · 同步`
                    : pending
                    ? '對帳待確認 · 同步銀行餘額'
                    : '同步永豐銀行交割戶餘額'}
                </button>
                {shouldShowTwT0ConfirmAction(isTw, reconCash) && (
                  <button
                    type="button"
                    disabled={syncingBank}
                    onClick={() => void handleSyncBankCash(true)}
                    className="inline-flex items-center gap-1 rounded-full border border-amber-500/50 bg-amber-500/18 px-3 py-1 text-[11px] font-semibold text-amber-200 hover:bg-amber-500/30 disabled:opacity-50"
                  >
                    確認今日交割已完成並同步
                  </button>
                )}
              </>
            ) : (
              <button
                type="button"
                onClick={onOpenSettings}
                className="inline-flex items-center gap-1.5 rounded-full border border-amber-500/45 bg-amber-500/12 px-3 py-1 text-[11px] font-semibold text-amber-200 hover:bg-amber-500/20"
              >
                ⚠️ {currentAccountLabel} 尚未連線 · 點此帶入憑證並讀取銀行現金
              </button>
            )}
          </div>
        )}

        {!isLiveAccount && (
          <GlobalLiveBreakdown
            summary={liveSummary}
            {...breakdownProps}
            toggleClassName="mx-auto mt-2 flex w-fit max-w-full flex-wrap items-center justify-center gap-1.5 rounded-2xl border border-[#00B578]/35 bg-[#00B578]/10 px-3 py-1 font-mono-num text-[11px] text-[#00B578]"
          >
            <span>實盤總資金（台股＋美股淨值）：</span>
            <strong className="text-white">
              {hideBalance
                ? '••••'
                : liveNetWorthUsd !== null
                ? displayCcy === 'USD'
                  ? fmtUsd(liveNetWorthUsd)
                  : fmtNativeTwd(liveNetWorthTwd ?? liveNetWorthUsd * liveFxRate, 0)
                : liveSummary?.degraded
                ? '讀取異常'
                : '載入中...'}
            </strong>
            {liveSummary?.balance_unconfirmed && (
              <span className="rounded bg-amber-500/20 px-1 py-0.5 text-[9px] text-amber-300">
                餘額待確認
              </span>
            )}
            {liveSummary?.valuation_uses_cost_fallback && (
              <span className="rounded bg-amber-500/20 px-1 py-0.5 text-[9px] text-amber-300">
                含成本估值
              </span>
            )}
            {liveSummary?.valuation_stale && (
              <span className="rounded bg-amber-500/20 px-1 py-0.5 text-[9px] text-amber-300">
                報價非即時
              </span>
            )}
            {liveSummary?.degraded && liveNetWorthUsd !== null && (
              <span
                className="rounded bg-amber-500/25 px-1 py-0.5 text-[9px] text-amber-300"
                title={liveSummary.degraded_reason}
              >
                ⚠️ 部分異常
              </span>
            )}
          </GlobalLiveBreakdown>
        )}

        {/* Clean 2-Pill Holdings & Available Cash Row */}
        <div className="mt-3.5 grid w-full grid-cols-2 gap-2">
          <div className="rounded-xl border border-[#22252C] bg-[#121316] px-3 py-2 text-left">
            <div className="text-[10px] text-[#848E9C]">
              {isSimAccount ? '模擬持倉價值' : '當前持倉價值'}
            </div>
            <div className="mt-0.5 font-mono-num text-sm font-bold text-white">
              {hideBalance ? '••••' : fmtMoney(summary.total_holdings_value_usd, ccy)}
            </div>
          </div>
          <div className="rounded-xl border border-[#00B578]/30 bg-[#121316] px-3 py-2 text-left">
            <div className="text-[10px] text-[#00B578]">
              {isSimAccount ? '模擬可下單自由現金' : '實際可下單自由現金'}
            </div>
            <div className="mt-0.5 font-mono-num text-sm font-bold text-[#00B578]">
              {hideBalance
                ? '••••'
                : dashboard.anti_default_guard?.cash_block_active
                ? `${fmtMoney(0, ccy)}（待對齊）`
                : fmtMoney(effectiveFreeCash, ccy)}
            </div>
          </div>
        </div>
      </div>

      {/* 5 Circular Quick-Action Buttons */}
      <div className="grid grid-cols-5 gap-1.5 py-1 text-center">
        {[
          {
            label: '開寬網格',
            icon: Bot,
            badge: '主力',
            action: () => onOpenTrade(isTw ? '2330' : 'SMH', 'bot'),
          },
          { label: '自組ETF', icon: Landmark, badge: isTw ? '台股' : '兩黨', action: onGoCustomETF },
          {
            label: '手動買賣',
            icon: ArrowLeftRight,
            action: () => onOpenTrade(isTw ? '0050' : 'TSLA', 'spot'),
          },
          {
            label: '機器人',
            icon: Bot,
            badge: summary.active_bots_count > 0 ? `${summary.active_bots_count}台` : undefined,
            action: onGoBots,
          },
          { label: '錢包三池', icon: Wallet, action: onGoWallet },
        ].map((btn) => {
          const Icon = btn.icon
          return (
            <button
              key={btn.label}
              type="button"
              onClick={btn.action}
              className="flex flex-col items-center gap-1.5"
            >
              <div className="relative flex h-11 w-11 items-center justify-center rounded-full bg-[#16181D] text-[#EAECEF] ring-1 ring-[#22252C] active:scale-95">
                <Icon className="h-5 w-5 text-[#F96A24]" />
                {btn.badge && (
                  <span className="absolute -right-2 -top-1.5 rounded-full bg-[#F96A24] px-1.5 py-0.5 text-[9px] font-bold text-white">
                    {btn.badge}
                  </span>
                )}
              </div>
              <span className="text-[11px] text-[#B7BDC6]">{btn.label}</span>
            </button>
          )
        })}
      </div>

      {/* Exact Image 4 Single-Line Megaphone Announcement Bar */}
      <button
        type="button"
        onClick={onGoBots}
        className="flex w-full items-center justify-between gap-2 rounded-xl border border-[#22252C] bg-[#121316] px-3 py-2.5 text-left"
      >
        <div className="flex min-w-0 items-center gap-2">
          <Megaphone className="h-4 w-4 shrink-0 text-[#F96A24]" />
          <span className="truncate text-xs text-[#EAECEF]">
            {(summary.queued_compensation_count ?? 0) > 0
              ? isTw
                ? `盤外意圖排隊 (${summary.queued_compensation_count}筆)：${
                    dashboard.market_session?.next_rth_exec_tw || '次一交易日 08:30'
                  } 起掛 ROD 限價單`
                : `開盤補償排隊 (${summary.queued_compensation_count}筆)：預計 ${
                    dashboard.market_session?.next_rth_exec_tw || '美股開盤緩衝後'
                  } 限價執行`
              : dashboard.market_session && !dashboard.market_session.can_execute_rth_now
              ? `${dashboard.market_session.label_zh.split('（')[0]} · ${
                  isTw
                    ? `${dashboard.market_session.next_rth_exec_tw} 起掛 ROD`
                    : `下次開盤補償 ${dashboard.market_session.next_rth_exec_tw}`
                }`
              : isTw
              ? `台股整股＋零股一次送齊 · 即時訂閱 ${dashboard.broker.subscribed_count ?? 0}/${dashboard.broker.subscription_limit ?? 150} 檔`
              : `${currentAccountId === 'ibkr' ? '' : '永豐 '}月額度已用 ${summary.monthly_quota_pct}%（${fmtMoney(
                  summary.monthly_traded_volume_usd,
                  'USD',
                  0
                )} / ${fmtMoney(summary.monthly_fee_cap_usd, 'USD', 0)}）`}
          </span>
        </div>
        <ChevronRight className="h-4 w-4 shrink-0 text-[#848E9C]" />
      </button>

      {/* My Positions Quick-Access Strip (click to K-line or set TP/SL directly!) */}
      {((dashboard.manual_positions || []).length > 0 ||
        (dashboard.bots || []).some((b) => b.total_shares > 0) ||
        allEtfs.some((e) => (e.market_value_usd ?? 0) > 0)) && (
        <div>
          <div className="mb-2.5 flex items-center justify-between">
            <h2 className="text-sm font-bold text-white">我的持倉</h2>
            <span className="text-[11px] text-[#848E9C]">點擊看 K 線 · 設定止盈止損</span>
          </div>
          <div className="space-y-2">
            {(dashboard.manual_positions || []).map((m) => {
              const pSum = summarizeProtectionPlan(positionProtections[m.symbol.toUpperCase()])
              return (
                <div
                  key={`mhome-mp-${m.symbol}`}
                  role="button"
                  tabIndex={0}
                  onClick={() => onOpenTrade(m.symbol, 'spot')}
                  onKeyDown={(e) => {
                    if (e.key === 'Enter' || e.key === ' ') {
                      e.preventDefault()
                      onOpenTrade(m.symbol, 'spot')
                    }
                  }}
                  className="flex cursor-pointer items-center justify-between gap-2 rounded-xl border border-[#22252C] bg-[#121316] p-3 text-left transition active:scale-[0.99]"
                >
                  <div className="min-w-0">
                    <div className="flex flex-wrap items-center gap-1.5">
                      <span className="font-mono-num text-sm font-bold text-white">{m.symbol}</span>
                      <span className="rounded bg-sky-500/18 px-1.5 py-0.5 text-[9px] font-semibold text-sky-400">
                        現股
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
                        : `${m.shares.toLocaleString()} 股 · 均 ${fmtPrice(m.avg_cost, ccy)} / 現 ${
                            m.current_price != null ? fmtPrice(m.current_price, ccy) : '—'
                          }`}
                    </div>
                  </div>
                  <div className="flex shrink-0 items-center gap-2">
                    <div className="text-right font-mono-num">
                      <div className="text-xs font-bold text-white">
                        {hideBalance ? '••••' : fmtMoney(m.market_value_usd, ccy, isTw ? 0 : 2)}
                      </div>
                      <div className={`text-[10px] font-semibold ${colors.pnlText(m.unrealized_pnl_usd)}`}>
                        {hideBalance
                          ? fmtSignedPct(m.unrealized_pnl_pct)
                          : `${fmtSignedMoney(m.unrealized_pnl_usd, ccy, isTw ? 0 : 2)} (${fmtSignedPct(
                              m.unrealized_pnl_pct,
                              1
                            )})`}
                      </div>
                    </div>
                    {onOpenProtection && (
                      <button
                        type="button"
                        onClick={(e) => {
                          e.stopPropagation()
                          onOpenProtection(m.symbol)
                        }}
                        className={`flex h-8 w-8 items-center justify-center rounded-lg ${
                          pSum.badgeText
                            ? 'bg-emerald-500/20 text-emerald-300'
                            : 'bg-[#1C1F26] text-[#F96A24]'
                        }`}
                        title="設定止盈止損"
                      >
                        <Shield className="h-4 w-4" />
                      </button>
                    )}
                  </div>
                </div>
              )
            })}
            {(dashboard.bots || [])
              .filter((b) => b.total_shares > 0)
              .map((b) => (
                <button
                  key={`mhome-bot-${b.id}`}
                  type="button"
                  onClick={() => onOpenTrade(b.symbol, 'bot', b.custom_etf_id)}
                  className="flex w-full items-center justify-between gap-2 rounded-xl border border-[#22252C] bg-[#121316] p-3 text-left transition active:scale-[0.99]"
                >
                  <div className="min-w-0">
                    <div className="flex items-center gap-1.5">
                      <span className="font-mono-num text-sm font-bold text-white">{b.symbol}</span>
                      <span className="rounded bg-[#F96A24]/18 px-1.5 py-0.5 text-[9px] font-semibold text-[#F96A24]">
                        機器人
                      </span>
                    </div>
                    <div className="mt-0.5 font-mono-num text-[11px] text-[#848E9C]">
                      {hideBalance ? '•••• 股' : `${b.total_shares.toLocaleString()} 股 · 點擊看 K 線`}
                    </div>
                  </div>
                  <div className="text-right font-mono-num">
                    <div className="text-xs font-bold text-white">
                      {hideBalance ? '••••' : fmtMoney(b.market_value_usd, ccy, isTw ? 0 : 2)}
                    </div>
                    <div className={`text-[10px] font-semibold ${colors.pnlText(b.unrealized_pnl_usd)}`}>
                      {hideBalance
                        ? fmtSignedPct(b.unrealized_pnl_pct)
                        : `${fmtSignedMoney(b.unrealized_pnl_usd, ccy, isTw ? 0 : 2)} (${fmtSignedPct(
                            b.unrealized_pnl_pct,
                            1
                          )})`}
                    </div>
                  </div>
                </button>
              ))}
          </div>
        </div>
      )}

      {/* My Custom ETFs Sparkline Cards (first-class stock-like quick access!) */}
      {customEtfCards.length > 0 && (
        <div>
          <div className="mb-2.5 flex items-center justify-between">
            <h2 className="text-sm font-bold text-white">我的自組 ETF</h2>
            <button
              type="button"
              onClick={onGoCustomETF}
              className="text-[11px] text-violet-300 hover:underline"
            >
              管理 / 新增 →
            </button>
          </div>
          <div className="grid grid-cols-2 gap-2.5">
            {customEtfCards.map((item) => {
              const noQuote = Boolean(item.quote_unavailable)
              const isUp = item.change_pct >= 0
              const strokeHex = isUp ? colors.upHex : colors.downHex
              const etfId = item.custom_etf_id || ''
              return (
                <div
                  key={`etf:${etfId}`}
                  role="button"
                  tabIndex={0}
                  onClick={() => onOpenTrade(item.symbol, 'spot', item.custom_etf_id)}
                  onKeyDown={(e) => {
                    if (e.key === 'Enter' || e.key === ' ') {
                      e.preventDefault()
                      onOpenTrade(item.symbol, 'spot', item.custom_etf_id)
                    }
                  }}
                  className="flex cursor-pointer flex-col justify-between rounded-xl border border-violet-500/30 bg-[#121316] p-3 text-left transition active:scale-[0.98]"
                >
                  <div className="min-w-0">
                    <div className="flex items-start justify-between gap-1">
                      <span className="truncate text-xs font-bold text-white">{item.name_zh}</span>
                      {onDeleteCustomEtf && etfId && (
                        <button
                          type="button"
                          disabled={deletingCustomEtfId === etfId}
                          title={`刪除自組 ETF $${item.symbol}`}
                          onClick={(e) => {
                            e.stopPropagation()
                            void onDeleteCustomEtf(etfId)
                          }}
                          className="-mr-1 -mt-1 flex h-6 w-6 shrink-0 items-center justify-center rounded-md text-[#848E9C] hover:bg-[#F23645]/15 hover:text-[#F23645] disabled:opacity-40"
                        >
                          <Trash2 className="h-3.5 w-3.5" />
                        </button>
                      )}
                    </div>
                    <div className="mt-0.5 flex items-center gap-1.5 font-mono-num text-[11px]">
                      <span className="text-violet-300">{item.symbol}</span>
                      <span
                        className={`font-semibold ${
                          noQuote ? 'text-amber-300' : colors.pnlText(item.change_pct)
                        }`}
                      >
                        {noQuote ? '無報價' : fmtSignedPct(item.change_pct, 1)}
                      </span>
                    </div>
                  </div>
                  <div className="mt-2.5 flex items-end justify-between gap-1">
                    <div className="font-mono-num">
                      <div className={`text-xs font-bold ${noQuote ? 'text-amber-300' : 'text-white'}`}>
                        {noQuote ? '—' : `NAV ${item.price.toFixed(2)}`}
                      </div>
                      <div className="text-[10px] text-[#848E9C]">
                        {item.constituent_count || 0} 檔成分股
                      </div>
                    </div>
                    {noQuote || !item.sparkline || item.sparkline.length < 2 ? (
                      <span className="font-mono-num text-[10px] text-[#5E6673]">看K線 →</span>
                    ) : (
                      <Sparkline
                        data={item.sparkline}
                        color={strokeHex}
                        width={72}
                        height={30}
                      />
                    )}
                  </div>
                </div>
              )
            })}
          </div>
        </div>
      )}

      {/* Exact Image 4 "熱門資產" Synced Watchlist Sparkline Cards */}
      <div>
        <div className="mb-2.5 flex items-center justify-between">
          <h2 className="text-sm font-bold text-white">我的自選標的 ({regularWatchlist.length})</h2>
          {onOpenScreener ? (
            <button
              type="button"
              onClick={onOpenScreener}
              className="text-[11px] font-semibold text-[#F96A24] hover:underline"
            >
              選股／產業篩選 →
            </button>
          ) : (
            <span className="text-[11px] text-[#848E9C]">點擊直接看盤下單</span>
          )}
        </div>
        <div className="grid grid-cols-2 gap-2.5">
          {hotCards.map((item) => {
            const noQuote = Boolean(item.quote_unavailable)
            const isUp = item.change_pct >= 0
            const strokeHex = isUp ? colors.upHex : colors.downHex
            return (
              <button
                key={item.symbol}
                type="button"
                onClick={() => onOpenTrade(item.symbol, item.category === 'core_stock' ? 'spot' : 'bot')}
                className="flex flex-col justify-between rounded-xl border border-[#22252C] bg-[#121316] p-3 text-left transition active:scale-[0.98]"
              >
                <div className="flex items-start justify-between gap-1">
                  <div className="min-w-0">
                    <div className="truncate text-xs font-bold text-white">
                      {shortLabels[item.symbol] || item.theme}
                    </div>
                    <div className="mt-0.5 flex items-center gap-1.5 font-mono-num text-[11px]">
                      <span className="text-[#B7BDC6]">{item.symbol}</span>
                      <span
                        className={`font-semibold ${
                          noQuote ? 'text-amber-300' : colors.pnlText(item.change_pct)
                        }`}
                      >
                        {noQuote ? '無報價' : fmtSignedPct(item.change_pct, 1)}
                      </span>
                    </div>
                  </div>
                </div>
                <div className="mt-2.5 flex items-end justify-between gap-1">
                  <div className="font-mono-num">
                    <div className={`text-xs font-bold ${noQuote ? 'text-amber-300' : 'text-white'}`}>
                      {noQuote ? '—' : fmtPrice(item.price, ccy)}
                    </div>
                    <div className="text-[10px] text-[#F96A24]">
                      {noQuote ? '高點 —' : `高點 ${item.drawdown_pct.toFixed(0)}%`}
                    </div>
                  </div>
                  {noQuote ? (
                    <span className="font-mono-num text-[10px] text-[#5E6673]">待報價</span>
                  ) : (
                    <Sparkline
                      data={item.sparkline || [item.low_52w, item.price]}
                      color={strokeHex}
                      width={72}
                      height={30}
                    />
                  )}
                </div>
              </button>
            )
          })}
        </div>
      </div>

      {/* Compact Three-Pool Status Strip */}
      <div className="rounded-xl border border-[#22252C] bg-[#121316] p-3.5">
        <div className="mb-2 flex items-center justify-between text-xs">
          <span className="font-bold text-white">三資金池水位（目標 50/30/20）</span>
          <button type="button" onClick={onGoWallet} className="text-[11px] text-[#F96A24]">
            管理 →
          </button>
        </div>
        <div className="flex h-2 w-full overflow-hidden rounded-full bg-[#1B1D22]">
          <div className="bg-[#F96A24]" style={{ width: `${gridPct}%` }} />
          <div className="bg-[#00B578]" style={{ width: `${emergencyPct}%` }} />
          <div className="bg-sky-400" style={{ width: `${corePct}%` }} />
          {customEtfPct > 0 && (
            <div className="bg-violet-400" style={{ width: `${customEtfPct}%` }} />
          )}
        </div>
        <div className="mt-2 flex flex-wrap justify-between gap-1 font-mono-num text-[10px] text-[#848E9C]">
          <span>寬網格 {gridPct}%</span>
          <span>應急預備 {emergencyPct}%</span>
          <span>核心個股 {corePct}%</span>
          {customEtfPct > 0 && <span className="text-violet-300">自組ETF {customEtfPct}%</span>}
        </div>
      </div>
    </div>
  )
}
