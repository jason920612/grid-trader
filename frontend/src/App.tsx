import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { createPortal } from 'react-dom'
import { App as CapApp } from '@capacitor/app'
import { StatusBar, Style } from '@capacitor/status-bar'
import {
  ArrowLeftRight,
  BarChart3,
  Bot,
  Check,
  Eye,
  EyeOff,
  Flame,
  Lock,
  Power,
  RefreshCw,
  Settings,
  ShieldAlert,
  ShieldCheck,
  Wallet,
  X,
} from 'lucide-react'
import {
  api,
  buildWsUrl,
  dismissUnknownOrderAlerts,
  ensureDeviceSession,
  formatReconciledAlertSummary,
  getSelectedAccountId,
  getServerUrl,
  getUnresolvedUnknownOrders,
  isNativeApp,
  isRemoteHostedOrigin,
  needsExplicitServerUrl,
  type PendingOrderRecord,
  reconcilePendingUnknownOrders,
  setSelectedAccountId,
  UNKNOWN_ORDER_EVENT,
  unknownOrderLabel,
} from './api'
import { AccountSwitcher } from './components/AccountSwitcher'
import { useAppDialog } from './components/AppDialogProvider'
import { popTopBackHandler } from './utils/backStack'
import {
  beginCustomEtfDelete,
  endCustomEtfDelete,
  isCustomEtfRequestable,
  publishLiveCustomEtfs,
  resetLiveCustomEtfs,
  withoutDeletedCustomEtfs,
} from './utils/liveCustomEtfs'
import { getImmediateBuyTranches, getTogglePauseConfirm } from './utils/botControls'
import { BotDetailModal } from './components/BotDetailModal'
import { BotsTab } from './components/BotsTab'
import { CashDeficitAckModal } from './components/CashDeficitAckModal'
import { CustomETFView } from './components/CustomETFView'
import { MarketsView } from './components/MarketsView'
import { MobileHomeView } from './components/MobileHomeView'
import { PositionProtectionModal } from './components/PositionProtectionModal'
import { type RightPanelMode } from './components/RightTradePanel'
import { ServerConnectScreen } from './components/ServerConnectScreen'
import { StockScreenerModal } from './components/StockScreenerPanel'
import { SettingsModal } from './components/SettingsModal'
import { TradingTerminalView } from './components/TradingTerminalView'
import { WalletLedgerView } from './components/WalletLedgerView'
import type {
  AccountSummary,
  BotItem,
  BrokerType,
  DashboardSnapshot,
  GlobalLiveSummary,
  OrderBookSnapshot,
  PoolPatchPayload,
  PositionProtectionPlan,
  Quote,
  WatchlistItem,
} from './types'
import { brokerCashForReview, formatMonitorStatusZh, shouldShowDeficitAckShortcut } from './utils/cashDisplay'
import { orderNotice } from './utils/orderNotice'
import { applySyncReport, reconcileDashboard, reconcileStatus, type DashboardRefresh } from './utils/reconcileStatus'
import { emptyTradingFeeds, refreshTradingFeeds, updateTradingFeeds } from './utils/tradingFeeds'
import {
  expectedQuoteStreamForAccount,
  parseLiveQuoteBatch,
  patchDashboardWithQuotes,
  patchWatchlistWithQuotes,
  type TimedLiveQuote,
} from './utils/liveQuotePatch'
import {
  accountCurrency,
  fmtMoney,
  isLiveAccount,
  isPaperAccount,
  isTwAccount,
} from './utils/format'
import { offHoursActionSuffix, orderCheckPlace, orderCheckPlaceForAccounts, sessionTradingLabel } from './utils/marketCopy'

type AppRoute = 'home' | 'markets' | 'bots' | 'trade' | 'etf' | 'wallet'

function useIsDesktop(): boolean {
  const [isDesktop, setIsDesktop] = useState(() =>
    typeof window !== 'undefined' ? window.innerWidth >= 1024 : true
  )
  useEffect(() => {
    const mq = window.matchMedia('(min-width: 1024px)')
    const handler = (e: MediaQueryListEvent) => setIsDesktop(e.matches)
    setIsDesktop(mq.matches)
    mq.addEventListener('change', handler)
    return () => mq.removeEventListener('change', handler)
  }, [])
  return isDesktop
}

function isTextKeyboardElement(el: Element | null): el is HTMLElement {
  if (!el || !(el instanceof HTMLElement)) return false
  if (el.isContentEditable) return true
  if (el instanceof HTMLTextAreaElement) return !el.readOnly && !el.disabled
  if (el instanceof HTMLInputElement) {
    if (el.readOnly || el.disabled) return false
    const nonKeyboardTypes = new Set([
      'checkbox',
      'radio',
      'range',
      'button',
      'submit',
      'reset',
      'color',
      'file',
      'hidden',
      'image',
    ])
    return !nonKeyboardTypes.has((el.type || 'text').toLowerCase())
  }
  return false
}

function useMobileKeyboardOpen(isDesktop: boolean) {
  const [keyboardOpen, setKeyboardOpen] = useState(false)

  useEffect(() => {
    if (isDesktop || typeof window === 'undefined') {
      setKeyboardOpen(false)
      return
    }
    let blurTimer: ReturnType<typeof setTimeout> | null = null
    let scrollTimer: ReturnType<typeof setTimeout> | null = null
    let baseWidth = window.innerWidth
    let baseHeight = Math.max(window.innerHeight, window.visualViewport?.height || 0)
    let minShrunkHeight: number | null = null
    let wasShrunk = false

    const handleFocusIn = (e: FocusEvent) => {
      if (!isTextKeyboardElement(e.target as Element | null)) return
      if (blurTimer) {
        clearTimeout(blurTimer)
        blurTimer = null
      }
      setKeyboardOpen(true)
      const target = e.target as HTMLElement
      if (scrollTimer) clearTimeout(scrollTimer)
      scrollTimer = setTimeout(() => {
        try {
          target.scrollIntoView({ block: 'center', behavior: 'smooth' })
        } catch {
          // ignore unsupported smooth scroll
        }
      }, 180)
    }

    const handleFocusOut = () => {
      if (blurTimer) clearTimeout(blurTimer)
      blurTimer = setTimeout(() => {
        if (!isTextKeyboardElement(document.activeElement)) {
          setKeyboardOpen(false)
          wasShrunk = false
          minShrunkHeight = null
        }
      }, 140)
    }

    const handleViewportResize = () => {
      const curW = window.innerWidth
      const curH = Math.min(window.innerHeight, window.visualViewport?.height || window.innerHeight)
      if (Math.abs(curW - baseWidth) > 80) {
        // P3-13: On orientation change while typing, do NOT trap `baseHeight` at the shrunken height!
        // Track `minShrunkHeight` so dismissing the keyboard afterwards still restores the bottom nav.
        baseWidth = curW
        if (isTextKeyboardElement(document.activeElement)) {
          baseHeight = Math.max(curH, window.screen?.availHeight ? Math.min(window.screen.availHeight, curH + 260) : curH)
          minShrunkHeight = curH
          wasShrunk = true
        } else {
          baseHeight = curH
          minShrunkHeight = null
          wasShrunk = false
        }
        return
      }
      if (curH > baseHeight) {
        baseHeight = curH
      }
      const drop = baseHeight - curH
      if (drop > 130) {
        wasShrunk = true
        minShrunkHeight = minShrunkHeight === null ? curH : Math.min(minShrunkHeight, curH)
        setKeyboardOpen(true)
      } else if (
        wasShrunk &&
        (drop < 70 || (minShrunkHeight !== null && curH - minShrunkHeight > 110))
      ) {
        // User dismissed keyboard via Android down-arrow even while input remained focused
        wasShrunk = false
        minShrunkHeight = null
        setKeyboardOpen(false)
      }
    }

    document.addEventListener('focusin', handleFocusIn, true)
    document.addEventListener('focusout', handleFocusOut, true)
    window.addEventListener('resize', handleViewportResize)
    window.visualViewport?.addEventListener('resize', handleViewportResize)
    return () => {
      if (blurTimer) clearTimeout(blurTimer)
      if (scrollTimer) clearTimeout(scrollTimer)
      document.removeEventListener('focusin', handleFocusIn, true)
      document.removeEventListener('focusout', handleFocusOut, true)
      window.removeEventListener('resize', handleViewportResize)
      window.visualViewport?.removeEventListener('resize', handleViewportResize)
    }
  }, [isDesktop])

  return keyboardOpen
}

/** Strip ETFs deleted from this tab, then publish the rest as the only ids charts/tickets may request. */
function admitDashboard(rawDash: DashboardSnapshot): DashboardSnapshot {
  const acct = rawDash.account?.account_id || rawDash.broker.broker_type
  const etfs = withoutDeletedCustomEtfs(acct, rawDash.custom_etfs || [], (e) => e.id)
  publishLiveCustomEtfs(acct, etfs)
  return { ...rawDash, custom_etfs: etfs }
}

export default function App() {
  const dialog = useAppDialog()
  const isDesktop = useIsDesktop()
  const mobileKeyboardOpen = useMobileKeyboardOpen(isDesktop)
  // Desktop defaults straight to the 3-column Pionex Terminal; Mobile defaults to Image 4 Mobile Home!
  const [route, setRoute] = useState<AppRoute>(() =>
    typeof window !== 'undefined' && window.innerWidth < 1024 ? 'home' : 'trade'
  )
  const [activeSymbol, setActiveSymbol] = useState('SMH')
  const [activeCustomEtfId, setActiveCustomEtfId] = useState<string | null>(null)
  const [deletingCustomEtfId, setDeletingCustomEtfId] = useState<string | null>(null)
  const deleteCustomEtfInFlightRef = useRef(false)
  const manageEtfSeqRef = useRef(0)
  const [manageEtfIntent, setManageEtfIntent] = useState<{
    id: string
    seq: number
    openEditor?: boolean
  } | null>(null)
  const [rightMode, setRightMode] = useState<RightPanelMode>('bot')

  const [dashboard, setDashboard] = useState<DashboardSnapshot | null>(null)
  const [watchlist, setWatchlist] = useState<WatchlistItem[]>([])
  const [positionProtections, setPositionProtections] = useState<Record<string, PositionProtectionPlan>>({})
  const [protectionModalSymbol, setProtectionModalSymbol] = useState<string | null>(null)
  const [screenerModalOpen, setScreenerModalOpen] = useState(false)
  const [marketsInitialTab, setMarketsInitialTab] = useState<'watchlist' | 'screener'>('watchlist')
  const [liveQuotesBySymbol, setLiveQuotesBySymbol] = useState<Record<string, TimedLiveQuote>>({})
  const [liveOrderBooks, setLiveOrderBooks] = useState<Record<string, OrderBookSnapshot>>({})
  const [activeBookFocus, setActiveBookFocus] = useState<Record<string, { symbol: string; lot: 'common' | 'odd' }>>({})
  const [wsConnected, setWsConnected] = useState(false)
  const [accounts, setAccounts] = useState<AccountSummary[]>([])
  const [globalLiveSummary, setGlobalLiveSummary] = useState<GlobalLiveSummary | null>(null)
  const [hideBalance, setHideBalance] = useState(false)
  const [legacyCredsWarning, setLegacyCredsWarning] = useState(false)
  const [killErrorBanner, setKillErrorBanner] = useState<string | null>(null)
  const [killBusy, setKillBusy] = useState(false)
  const killInFlightRef = useRef(false)
  const [unknownOrderAlerts, setUnknownOrderAlerts] = useState<PendingOrderRecord[]>(() =>
    getUnresolvedUnknownOrders()
  )
  const [switchingToAccount, setSwitchingToAccount] = useState<BrokerType | null>(null)
  const [selectedBotId, setSelectedBotId] = useState<string | null>(null)
  const [settingsOpen, setSettingsOpen] = useState(false)
  const [globalDeficitAckOpen, setGlobalDeficitAckOpen] = useState(false)
  const [refreshKey, setRefreshKey] = useState(0)
  const [tradingFeeds, setTradingFeeds] = useState(emptyTradingFeeds)
  const [failedFeeds, setFailedFeeds] = useState<string[]>([])
  const currentServer = getServerUrl()
  const reviewKeys = useMemo(() => new Map<string, string>(), [currentServer])
  const [toast, setToast] = useState<string | null>(null)

  const [needsPin, setNeedsPin] = useState(false)
  const [pinInput, setPinInput] = useState('')
  const [pinErr, setPinErr] = useState('')
  const [serverConnectMode, setServerConnectMode] = useState<
    null | 'first_run' | 'unreachable' | 'switch'
  >(() => (needsExplicitServerUrl() ? 'first_run' : null))
  const [connEpoch, setConnEpoch] = useState(0)
  const [loadError, setLoadError] = useState<string | null>(null)
  const [lastUpdatedAt, setLastUpdatedAt] = useState<string | null>(null)

  const notify = useCallback((raw: string) => {
    const msg = orderNotice(raw)
    setToast(msg)
    setTimeout(() => {
      setToast((cur) => (cur === msg ? null : cur))
    }, 3600)
  }, [])

  const loadSeqRef = useRef(0)
  const appliedSeqRef = useRef(0)
  const dashboardForOrders = useRef<Promise<DashboardSnapshot | null> | null>(null)
  const wsRefreshTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null)
  const activeAcctRef = useRef<BrokerType | ''>('')
  const priceOverridesRef = useRef<Record<string, number> | undefined>(undefined)
  const lastLiveClockMsRef = useRef(0)

  const loadAll = useCallback(async () => {
    if (needsExplicitServerUrl()) {
      setServerConnectMode('first_run')
      return
    }
    const seq = ++loadSeqRef.current
    const reqServerUrl = getServerUrl()
    const stale = () => seq < appliedSeqRef.current || getServerUrl() !== reqServerUrl
    try {
      const dashboardRequest = api.getDashboard()
      // Start both feeds together. A failed dashboard must never substitute a
      // previous refresh's ETF flags for the current orders.
      dashboardForOrders.current = dashboardRequest.catch(() => null)
      setRefreshKey(k => k + 1)
      const watchlistRequest = api.getWatchlist().catch(() => null)
      const accountsRequest = api.listAccounts().catch(() => null)
      const protectionsRequest = api.getPositionProtections().catch(() => null)
      const rawDash = await dashboardRequest
      const resolvedId = rawDash.account?.account_id || (await accountsRequest)?.active_account_id || rawDash.broker.broker_type
      // On first entry, choose an instrument in the account's market before mounting the ticket.
      const initialWatchlist = activeAcctRef.current !== resolvedId ? await watchlistRequest : undefined
      if (stale()) return
      const pinnedId = getSelectedAccountId()
      if (pinnedId && resolvedId && pinnedId !== resolvedId) return
      if (!pinnedId && resolvedId) setSelectedAccountId(resolvedId)
      appliedSeqRef.current = seq
      const dash = admitDashboard(rawDash)
      if (resolvedId && activeAcctRef.current && activeAcctRef.current !== resolvedId) {
        setLiveQuotesBySymbol({})
        setLiveOrderBooks({})
        setActiveBookFocus({})
        setPositionProtections({})
        setProtectionModalSymbol(null)
        setScreenerModalOpen(false)
        setTradingFeeds(emptyTradingFeeds)
        setWatchlist([])
      }
      if (initialWatchlist !== undefined) {
        const first = initialWatchlist?.find(w => !w.is_custom_etf && w.category !== 'custom_etf')?.symbol
        const tw = isTwAccount(resolvedId)
        setActiveSymbol(cur => tw === /^\d{4,6}[A-Z]?$/.test(cur) ? cur : first || (tw ? '2330' : 'SMH'))
      }
      activeAcctRef.current = resolvedId
      priceOverridesRef.current = dash.price_overrides
      setDashboard(previous => reconcileDashboard(previous, dash))
      if (dash.global_live_summary) setGlobalLiveSummary(dash.global_live_summary)
      const validEtfIds = new Set((dash.custom_etfs || []).map(e => e.id))
      setActiveCustomEtfId(id => id && validEtfIds.has(id) ? id : null)
      setNeedsPin(false)
      setLoadError(null)
      if (dash.settings?.has_pin) void ensureDeviceSession(true)
      setLastUpdatedAt(new Date().toLocaleTimeString('zh-TW', {
        hour: '2-digit', minute: '2-digit', second: '2-digit', hour12: false,
      }))
      setServerConnectMode(cur => cur === 'switch' ? 'switch' : null)

      // Optional feeds can arrive later. A failure keeps the last successful value for this account.
      const markFeed = (name: string, ok: boolean) => {
        setFailedFeeds(prev => {
          if (ok === !prev.includes(name)) return prev
          return ok ? prev.filter(f => f !== name) : [...prev, name]
        })
      }
      void watchlistRequest.then(rows => {
        if (stale()) return
        markFeed('自選清單', Array.isArray(rows))
        if (!Array.isArray(rows)) return
        setWatchlist(withoutDeletedCustomEtfs(resolvedId, rows, w => w.custom_etf_id))
      })
      void accountsRequest.then(result => {
        if (stale()) return
        markFeed('帳號清單', Boolean(result?.accounts))
        if (!result?.accounts) return
        setAccounts(result.accounts)
        setLegacyCredsWarning(Boolean(result.legacy_credentials_need_assignment))
        if (!dash.global_live_summary && result.global_live_summary) setGlobalLiveSummary(result.global_live_summary)
      })
      void protectionsRequest.then(rows => {
        if (stale()) return
        markFeed('止盈止損設定', Array.isArray(rows))
        if (!Array.isArray(rows)) return
        const nextMap: Record<string, PositionProtectionPlan> = {}
        for (const p of rows) {
          if (p && p.symbol) nextMap[p.symbol.toUpperCase()] = p
        }
        setPositionProtections(nextMap)
      })
    } catch (err) {
      if (stale()) return
      appliedSeqRef.current = seq
      const msg = (err as Error).message
      if (msg === 'UNAUTHORIZED_PIN') {
        setNeedsPin(true)
        setLoadError(null)
      } else if (msg === 'NO_SERVER_URL') {
        setServerConnectMode('first_run')
        setLoadError(null)
      } else if (msg === 'NETWORK_UNREACHABLE' && !activeAcctRef.current) {
        setServerConnectMode(cur => cur || 'unreachable')
      } else {
        setLoadError(orderNotice(err, undefined, '無法更新帳戶資料，請稍後重試。'))
        setDashboard(prev => prev && !isPaperAccount(prev.account?.account_id || prev.broker.broker_type)
          ? applySyncReport(prev, null) : prev)
      }
    }
  }, [])

  const feedAccount = dashboard?.account?.account_id || dashboard?.broker.broker_type
  const effectiveDesktopRoute: AppRoute =
    isDesktop && (route === 'home' || route === 'bots') ? 'trade' : route
  const showHistory = effectiveDesktopRoute === 'trade' || effectiveDesktopRoute === 'wallet'
  const readOrders = showHistory || unknownOrderAlerts.some(alert => alert.accountId === feedAccount)
  useEffect(() => {
    if (!feedAccount || !readOrders || needsPin || serverConnectMode) return
    const server = getServerUrl()
    const snapshot = dashboardForOrders.current
    let alive = true
    const current = () => alive && activeAcctRef.current === feedAccount && getServerUrl() === server
    void refreshTradingFeeds(api, feedAccount, async update => {
      if (!current()) return
      setTradingFeeds(prev => updateTradingFeeds(prev, update))
      if (update.feed === 'orders' && update.rows) {
        const pending = getUnresolvedUnknownOrders().filter(r => r.accountId === feedAccount)
        if (!pending.length) return
        const hasEtf = pending.some(r => r.kind === 'etf')
        const needsQueue = hasEtf || pending.some(r => r.kind === 'manual_bot')
        // The dashboard only includes current reservations. The full list also
        // identifies executed next-day sales and completed basket children.
        const [dash, compensations] = await Promise.all([
          hasEtf ? snapshot : null,
          needsQueue ? api.getCompensationOrders(feedAccount).catch(() => null) : null,
        ])
        if (!current() || snapshot !== dashboardForOrders.current) return
        const sameAccount = dash && (dash.account?.account_id || dash.broker.broker_type) === feedAccount
        const cleared = reconcilePendingUnknownOrders(feedAccount, update.rows,
          sameAccount ? dash.custom_etfs : undefined, Array.isArray(compensations) ? compensations : null)
        if (cleared.length) notify(`已核對委託紀錄，自動解除狀態不明警示：${formatReconciledAlertSummary(cleared)}`)
      }
    }, showHistory)
    return () => { alive = false }
  }, [feedAccount, readOrders, showHistory, refreshKey, serverConnectMode, needsPin, notify])

  useEffect(() => {
    const syncAlerts = () => setUnknownOrderAlerts(getUnresolvedUnknownOrders())
    window.addEventListener(UNKNOWN_ORDER_EVENT, syncAlerts)
    window.addEventListener('storage', syncAlerts)
    return () => {
      window.removeEventListener(UNKNOWN_ORDER_EVENT, syncAlerts)
      window.removeEventListener('storage', syncAlerts)
    }
  }, [])

  useEffect(() => {
    loadAll()
  }, [loadAll, connEpoch])

  // Safe self-recovery: when initial dashboard load hits a transient error (e.g. 502/503 during restart),
  // automatically retry every 5s instead of staying stuck on an error screen waiting for manual click.
  useEffect(() => {
    if (dashboard || !loadError || needsPin || serverConnectMode === 'first_run') return
    const retryTimer = setInterval(() => {
      if (document.visibilityState === 'visible') {
        loadAll()
      }
    }, 5000)
    return () => clearInterval(retryTimer)
  }, [dashboard, loadError, needsPin, serverConnectMode, loadAll])

  // Native Android StatusBar & hardware Back-button behavior
  useEffect(() => {
    if (!isNativeApp()) return
    StatusBar.setStyle({ style: Style.Dark }).catch(() => {})
    StatusBar.setBackgroundColor({ color: '#08090B' }).catch(() => {})
    StatusBar.setOverlaysWebView({ overlay: false }).catch(() => {})

    let disposed = false
    let handle: { remove: () => Promise<void> } | null = null
    CapApp.addListener('backButton', () => {
      // P2-5: Always cancel topmost confirmation dialog / AccountSwitcher overlay FIRST!
      if (popTopBackHandler()) {
        return
      }
      if (screenerModalOpen) {
        setScreenerModalOpen(false)
      } else if (protectionModalSymbol) {
        setProtectionModalSymbol(null)
      } else if (globalDeficitAckOpen) {
        setGlobalDeficitAckOpen(false)
      } else if (settingsOpen) {
        setSettingsOpen(false)
      } else if (selectedBotId) {
        setSelectedBotId(null)
      } else if (serverConnectMode === 'switch') {
        setServerConnectMode(null)
      } else if (route !== 'home') {
        setRoute('home')
      } else {
        CapApp.minimizeApp().catch(() => {})
      }
    })
      .then((h) => {
        if (disposed) {
          h.remove().catch(() => {})
          return
        }
        handle = h
      })
      .catch(() => {})

    return () => {
      disposed = true
      handle?.remove().catch(() => {})
    }
  }, [screenerModalOpen, protectionModalSymbol, globalDeficitAckOpen, settingsOpen, selectedBotId, serverConnectMode, route])

  // P2-13: WebSocket live push + pong watchdog + reconnect reload + foreground/30s fallback refresh
  useEffect(() => {
    if (serverConnectMode === 'first_run' || needsPin) return
    if (needsExplicitServerUrl()) return

    let ws: WebSocket | null = null
    let timer: ReturnType<typeof setTimeout> | null = null
    let pingTimer: ReturnType<typeof setInterval> | null = null
    let pongWatchdog: ReturnType<typeof setTimeout> | null = null
    let alive = true

    const clearHeartbeats = () => {
      if (pingTimer) {
        clearInterval(pingTimer)
        pingTimer = null
      }
      if (pongWatchdog) {
        clearTimeout(pongWatchdog)
        pongWatchdog = null
      }
    }

    const connect = async () => {
      if (!alive) return
      try {
        let ticket: string
        try {
          const res = await api.issueWsTicket()
          ticket = res.ticket
        } catch (err) {
          if (!alive) return
          if ((err as Error)?.message === 'UNAUTHORIZED_PIN') {
            setNeedsPin(true)
            return
          }
          // Server unreachable or transient failure: retry later without firing a doomed WS handshake
          timer = setTimeout(connect, 4500)
          return
        }
        if (!alive) return
        ws = new WebSocket(buildWsUrl(ticket))
        ws.onopen = () => {
          setWsConnected(true)
          // Always resync state immediately upon WS (re)connection so missed events are recovered
          loadAll()
          clearHeartbeats()
          pingTimer = setInterval(() => {
            if (ws && ws.readyState === WebSocket.OPEN) {
              try {
                ws.send('ping')
                if (pongWatchdog) clearTimeout(pongWatchdog)
                pongWatchdog = setTimeout(() => {
                  try {
                    ws?.close()
                  } catch {
                    // ignore
                  }
                }, 10000)
              } catch {
                // ignore
              }
            }
          }, 25000)
        }
        ws.onmessage = (evt) => {
          try {
            const parsed = JSON.parse(String(evt.data || '{}'))
            if (parsed?.type === 'pong') {
              if (pongWatchdog) {
                clearTimeout(pongWatchdog)
                pongWatchdog = null
              }
              return
            }
            if (parsed?.type === 'quotes') {
              // Audit P3: a `quotes` frame NEVER falls through to debounced loadAll() even if rows are filtered out.
              const quoteBatch = parseLiveQuoteBatch(parsed)
              if (!quoteBatch) return
              const curAcct = activeAcctRef.current || getSelectedAccountId()
              const expected = expectedQuoteStreamForAccount(curAcct)
              if (!expected || quoteBatch.market !== expected.market || quoteBatch.tier !== expected.tier) return
              const nowMs = Date.now()
              const bySymbol = new Map<string, Quote>()
              for (const q of quoteBatch.quotes) {
                bySymbol.set(q.symbol.toUpperCase(), q)
              }
              const overrides = priceOverridesRef.current
              setLiveQuotesBySymbol((prev) => {
                let mutated = false
                const next = { ...prev }
                for (const [sym, q] of bySymbol) {
                  if (overrides && Object.prototype.hasOwnProperty.call(overrides, sym)) continue
                  const old = prev[sym]?.quote
                  if (
                    old &&
                    old.price === q.price &&
                    old.change_pct === q.change_pct &&
                    old.is_stale === q.is_stale &&
                    old.is_halted === q.is_halted &&
                    old.extended_price === q.extended_price &&
                    nowMs - prev[sym].receivedAtMs < 5000
                  ) {
                    continue
                  }
                  next[sym] = { quote: q, receivedAtMs: nowMs }
                  mutated = true
                }
                return mutated ? next : prev
              })
              setWatchlist((prev) => patchWatchlistWithQuotes(prev, bySymbol, overrides).next)
              setDashboard((prev) => patchDashboardWithQuotes(prev, bySymbol).next)
              if (nowMs - lastLiveClockMsRef.current >= 1000) {
                lastLiveClockMsRef.current = nowMs
                setLastUpdatedAt(
                  new Date(nowMs).toLocaleTimeString('zh-TW', {
                    hour: '2-digit',
                    minute: '2-digit',
                    second: '2-digit',
                    hour12: false,
                  })
                )
              }
              return
            }
            if (parsed?.type === 'orderbook_focus') {
              const curAcct = activeAcctRef.current || getSelectedAccountId()
              const expected = expectedQuoteStreamForAccount(curAcct)
              if (
                expected &&
                parsed.market === expected.market &&
                parsed.tier === expected.tier &&
                typeof parsed.symbol === 'string' &&
                parsed.symbol
              ) {
                const rawSym = parsed.symbol.trim().toUpperCase()
                const normSym =
                  parsed.market === 'TW'
                    ? rawSym.replace(/\.TWO$|\.TW$/, '')
                    : rawSym
                const fLot: 'common' | 'odd' = parsed.lot === 'odd' ? 'odd' : 'common'
                const streamKey = `${parsed.market}:${parsed.tier}`
                setActiveBookFocus((prev) => {
                  const cur = prev[streamKey]
                  if (cur && cur.symbol === normSym && cur.lot === fLot) return prev
                  return {
                    ...prev,
                    [streamKey]: { symbol: normSym, lot: fLot },
                  }
                })
              }
              return
            }
            if (parsed?.type === 'orderbook') {
              const curAcct = activeAcctRef.current || getSelectedAccountId()
              const expected = expectedQuoteStreamForAccount(curAcct)
              if (
                expected &&
                parsed.market === expected.market &&
                parsed.tier === expected.tier &&
                parsed.orderbook &&
                typeof parsed.orderbook === 'object'
              ) {
                const ob = parsed.orderbook as OrderBookSnapshot
                const rawSym = String(ob.symbol || parsed.symbol || '').trim().toUpperCase()
                if (!rawSym) return
                const ovs = priceOverridesRef.current
                if (ovs && Object.prototype.hasOwnProperty.call(ovs, rawSym)) return
                const normSym =
                  parsed.market === 'TW'
                    ? rawSym.replace(/\.TWO$|\.TW$/, '')
                    : rawSym
                const lot: 'common' | 'odd' = ob.lot === 'odd' ? 'odd' : 'common'
                const streamKey = `${parsed.market}:${parsed.tier}`
                const bookKey = `${streamKey}:${normSym}:${lot}`
                setActiveBookFocus((prev) => {
                  const cur = prev[streamKey]
                  if (cur && cur.symbol === normSym && cur.lot === lot) return prev
                  return {
                    ...prev,
                    [streamKey]: { symbol: normSym, lot },
                  }
                })
                setLiveOrderBooks((prev) => {
                  const existing = prev[bookKey]
                  const prevTs = existing?.updated_at ? Date.parse(existing.updated_at) : 0
                  const nextTs = ob.updated_at ? Date.parse(ob.updated_at) : 0
                  if (prevTs > 0 && nextTs > 0 && nextTs < prevTs) return prev
                  return { ...prev, [bookKey]: ob }
                })
              }
              return
            }
          } catch {
            // non-JSON push -> still refresh
          }
          if (wsRefreshTimerRef.current) clearTimeout(wsRefreshTimerRef.current)
          wsRefreshTimerRef.current = setTimeout(() => {
            wsRefreshTimerRef.current = null
            loadAll()
          }, 250)
        }
        ws.onclose = () => {
          setWsConnected(false)
          setLiveOrderBooks({})
          setActiveBookFocus({})
          clearHeartbeats()
          if (alive) timer = setTimeout(connect, 4500)
        }
      } catch {
        if (alive) timer = setTimeout(connect, 4500)
      }
    }
    connect()

    const handleVisible = () => {
      if (document.visibilityState === 'visible') {
        loadAll()
      }
    }
    const handleOnline = () => loadAll()
    document.addEventListener('visibilitychange', handleVisible)
    window.addEventListener('online', handleOnline)

    let appStateHandle: { remove: () => Promise<void> } | null = null
    if (isNativeApp()) {
      CapApp.addListener('appStateChange', ({ isActive }) => {
        if (isActive) loadAll()
      })
        .then((h) => {
          appStateHandle = h
        })
        .catch(() => {})
    }

    // 30s safety fallback polling while page is visible
    const fallbackPoll = setInterval(() => {
      if (document.visibilityState === 'visible') {
        loadAll()
      }
    }, 30000)

    return () => {
      alive = false
      if (timer) clearTimeout(timer)
      if (wsRefreshTimerRef.current) {
        clearTimeout(wsRefreshTimerRef.current)
        wsRefreshTimerRef.current = null
      }
      clearHeartbeats()
      clearInterval(fallbackPoll)
      document.removeEventListener('visibilitychange', handleVisible)
      window.removeEventListener('online', handleOnline)
      appStateHandle?.remove().catch(() => {})
      ws?.close()
    }
  }, [loadAll, connEpoch, serverConnectMode, needsPin])

  const handleBookFocusReclaimed = useCallback(
    (streamKey: string, normSym: string, lot: 'common' | 'odd') => {
      setActiveBookFocus((prev) => {
        const cur = prev[streamKey]
        if (cur && cur.symbol === normSym && cur.lot === lot) return prev
        return { ...prev, [streamKey]: { symbol: normSym, lot } }
      })
    },
    []
  )

  const handlePinUnlock = async () => {
    try {
      await api.verifyPin(pinInput)
      setPinInput('')
      setPinErr('')
      setNeedsPin(false)
      setConnEpoch((e) => e + 1)
      await loadAll()
    } catch {
      setPinErr('PIN 碼錯誤，請重新輸入')
    }
  }

  if (serverConnectMode) {
    return (
      <>
        {unknownOrderAlerts.length > 0 && (
          <div
            role="alert"
            className="flex flex-wrap items-center justify-between gap-2 border-b-2 border-amber-400 bg-[#3B1E08] px-3.5 py-2 text-xs font-bold text-amber-100"
          >
            <div className="flex min-w-0 flex-1 items-start gap-2">
              <ShieldAlert className="mt-0.5 h-4 w-4 shrink-0 text-amber-300" />
              <div>
                ⚠️ 委託結果不明（{unknownOrderAlerts.map(unknownOrderLabel).join('、')}）— 連線恢復後請先檢查{orderCheckPlaceForAccounts(unknownOrderAlerts.map((u) => u.accountId))}，切勿重複送單！
              </div>
            </div>
          </div>
        )}
        <ServerConnectScreen
          reason={serverConnectMode}
          onConnected={async () => {
            // P2-3: Immediately discard previous server's dashboard & advance sequence BEFORE loading new server
            // so old server UI can NEVER send orders to new server or re-pin the tab!
            const bumped = ++loadSeqRef.current
            appliedSeqRef.current = bumped
            resetLiveCustomEtfs()
            activeAcctRef.current = ''
            priceOverridesRef.current = undefined
            setLiveQuotesBySymbol({})
            setLiveOrderBooks({})
            setActiveBookFocus({})
            setPositionProtections({})
            setProtectionModalSymbol(null)
            setScreenerModalOpen(false)
            setActiveCustomEtfId(null)
            setManageEtfIntent(null)
            setDashboard(null)
            setTradingFeeds(emptyTradingFeeds)
            setFailedFeeds([])
            setWatchlist([])
            setAccounts([])
            setGlobalLiveSummary(null)
            setSelectedBotId(null)
            setSettingsOpen(false)
            setGlobalDeficitAckOpen(false)
            setKillErrorBanner(null)
            setLoadError(null)
            setServerConnectMode(null)
            setConnEpoch((e) => e + 1)
            await loadAll()
          }}
          onCancel={
            serverConnectMode === 'switch' && dashboard
              ? () => setServerConnectMode(null)
              : undefined
          }
        />
      </>
    )
  }

  if (needsPin) {
    return (
      <div className="pt-safe pb-safe flex min-h-screen items-center justify-center bg-[#08090B] p-4">
        <div className="w-full max-w-sm rounded-2xl border border-[#22252C] bg-[#121316] p-6 text-center shadow-2xl">
          <div className="mx-auto flex h-12 w-12 items-center justify-center rounded-2xl bg-[#F96A24]/15 text-[#F96A24]">
            <Lock className="h-6 w-6" />
          </div>
          <h1 className="mt-3 text-base font-bold text-white">GridTrader 安全驗證</h1>
          <p className="mt-1 text-xs text-[#848E9C]">請輸入存取 PIN 碼</p>
          <input
            type="password"
            value={pinInput}
            onChange={(e) => setPinInput(e.target.value)}
            onKeyDown={(e) => e.key === 'Enter' && handlePinUnlock()}
            placeholder="輸入 PIN 碼"
            className="mt-4 w-full rounded-xl border border-[#2B2F36] bg-[#1B1D22] px-4 py-3 text-center font-mono-num text-lg tracking-widest text-white focus:border-[#F96A24] focus:outline-none"
          />
          {pinErr && <p className="mt-2 text-xs text-[#F23645]">{pinErr}</p>}
          <button
            type="button"
            onClick={handlePinUnlock}
            className="mt-4 w-full rounded-xl bg-[#F96A24] py-2.5 text-sm font-bold text-white hover:bg-[#FF7A38]"
          >
            解鎖進入
          </button>
          {!isRemoteHostedOrigin() && (isNativeApp() || getServerUrl()) && (
            <button
              type="button"
              onClick={() => setServerConnectMode('switch')}
              className="mt-3 text-xs text-[#848E9C] underline hover:text-white"
            >
              變更後端伺服器位址
            </button>
          )}
        </div>
      </div>
    )
  }

  if (!dashboard) {
    return (
      <div className="flex min-h-screen flex-col items-center justify-center gap-3 bg-[#08090B] p-4 text-center text-[#848E9C]">
        {loadError ? (
          <>
            <ShieldAlert className="h-7 w-7 text-[#F23645]" />
            <p className="text-sm font-bold text-white">無法載入 GridTrader 資料</p>
            <p className="max-w-sm text-xs text-rose-300">{loadError}</p>
            <p className="text-[11px] text-[#848E9C]">系統正每 5 秒自動嘗試安全恢復連線…</p>
            <div className="mt-2 flex items-center gap-2">
              <button
                type="button"
                onClick={() => {
                  setLoadError(null)
                  loadAll()
                }}
                className="rounded-lg bg-[#F96A24] px-4 py-1.5 text-xs font-bold text-white hover:bg-[#FF7A38]"
              >
                立即重試
              </button>
              {(isNativeApp() || getServerUrl()) && (
                <button
                  type="button"
                  onClick={() => setServerConnectMode('switch')}
                  className="rounded-lg border border-[#2B2F36] bg-[#16181D] px-3.5 py-1.5 text-xs text-[#B7BDC6] hover:text-white"
                >
                  切換伺服器位址
                </button>
              )}
            </div>
          </>
        ) : (
          <>
            <RefreshCw className="h-6 w-6 animate-spin text-[#F96A24]" />
            <p className="text-xs">正在連線 GridTrader 交易終端...</p>
            {(isNativeApp() || getServerUrl()) && (
              <button
                type="button"
                onClick={() => setServerConnectMode('switch')}
                className="mt-2 rounded-lg border border-[#2B2F36] bg-[#16181D] px-3.5 py-1.5 text-xs text-[#B7BDC6] hover:text-white"
              >
                切換伺服器位址
              </button>
            )}
          </>
        )}
      </div>
    )
  }

  const { broker, settings, summary, bots } = dashboard
  const selectedBot: BotItem | null = bots.find((b) => b.id === selectedBotId) || null
  const currentAccountId: BrokerType = dashboard.account?.account_id || broker.broker_type
  const currentCurrency = dashboard.account?.currency || accountCurrency(currentAccountId)
  const currentIsTw = isTwAccount(currentAccountId)
  const currentAccountLabel =
    dashboard.account?.label ||
    accounts.find((a) => a.account_id === currentAccountId)?.label ||
    (currentAccountId === 'shioaji_live'
      ? '永豐美股實盤'
      : currentAccountId === 'shioaji_sim'
      ? '永豐美股模擬'
      : currentAccountId === 'shioaji_tw_live'
      ? '永豐台股實盤'
      : currentAccountId === 'shioaji_tw_sim'
      ? '永豐台股模擬'
      : currentAccountId === 'paper_tw'
      ? '台股紙上模擬'
      : currentAccountId === 'ibkr'
      ? 'IBKR 美股'
      : '美股紙上模擬')
  const isLive = isLiveAccount(currentAccountId)
  // P1-5: Never display a killed account inside the green "背景持續保護中" banner!
  const backgroundProtectedAccounts = accounts.filter(
    (a) => a.account_id !== currentAccountId && a.is_monitored_in_background && !a.kill_switch
  )
  const backgroundKilledLiveAccounts = accounts.filter(
    (a) => a.account_id !== currentAccountId && isLiveAccount(a.account_id) && Boolean(a.kill_switch)
  )
  // P1-4: Surface any unhealthy monitored account (active OR background-monitored) directly on the main screen!
  const unhealthyMonitoredAccounts = accounts.filter(
    (a) =>
      (a.is_active || a.is_monitored_in_background || a.account_id === currentAccountId) &&
      (Boolean(a.summary_error) ||
        ['error', 'timeout', 'stale', 'stopped'].includes(a.monitor_status || ''))
  )
  const currentAccountSummary = accounts.find((a) => a.account_id === currentAccountId)
  const refreshCurrent: DashboardRefresh = async report => {
    if (currentAccountId !== activeAcctRef.current || currentServer !== getServerUrl()) return
    if (report !== undefined) {
      // Invalidate dashboard reads that started before this sync, even if they finish later.
      appliedSeqRef.current = ++loadSeqRef.current
      setDashboard(prev => prev && applySyncReport(prev, report))
    }
    await loadAll()
  }
  const failed = [
    ...(loadError ? ['帳戶總覽與對帳'] : []),
    ...failedFeeds,
    ...(readOrders && tradingFeeds.ordersFailed ? ['委託紀錄'] : []),
    ...(showHistory && tradingFeeds.ledgerFailed ? ['資金流水帳'] : []),
  ]
  const reconciliation = reconcileStatus(dashboard.reconciliation, isPaperAccount(currentAccountId))

  const handleSwitchAccount = async (targetId: BrokerType, confirmLiveSwitch = false) => {
    setSwitchingToAccount(targetId)
    try {
      const res = await api.switchAccount(targetId, confirmLiveSwitch)
      // P0-1: Fetch target account's dashboard & watchlist FIRST with explicit X-Account-Id header
      // BEFORE changing _tabAccountId — if the fetch fails (500/502/504/network), tab stays safely pinned to old account!
      const [rawNextDash, rawNextWl, nextAccts, nextProts] = await Promise.all([
        api.getDashboard(targetId),
        api.getWatchlist(targetId),
        // P2-2: Account switcher list is optional during switch so a corrupt unrelated account NEVER blocks Paper -> Live!
        api.listAccounts().catch(() => null),
        api.getPositionProtections(targetId).catch(() => null),
      ])
      const returnedId = rawNextDash.account?.account_id || rawNextDash.broker.broker_type
      if (returnedId !== targetId) {
        throw new Error(`伺服器回傳帳號不一致（預期 ${targetId}，實際 ${returnedId}）`)
      }
      // Atomically commit tab binding + new dashboard together (ZERO stale Paper window!)
      const bumped = ++loadSeqRef.current
      appliedSeqRef.current = bumped
      setSelectedAccountId(targetId)
      activeAcctRef.current = targetId
      const nextDash = admitDashboard(rawNextDash)
      dashboardForOrders.current = Promise.resolve(nextDash)
      const nextWl = withoutDeletedCustomEtfs(targetId, rawNextWl, w => w.custom_etf_id)
      setTradingFeeds(emptyTradingFeeds)
      setLoadError(null)
      setFailedFeeds([...(nextAccts ? [] : ['帳號清單']), ...(nextProts ? [] : ['止盈止損設定'])])
      priceOverridesRef.current = nextDash.price_overrides
      setLiveQuotesBySymbol({})
      setLiveOrderBooks({})
      setActiveBookFocus({})
      setProtectionModalSymbol(null)
      setScreenerModalOpen(false)
      const nextProtMap: Record<string, PositionProtectionPlan> = {}
      if (Array.isArray(nextProts)) {
        for (const p of nextProts) {
          if (p && p.symbol) nextProtMap[p.symbol.toUpperCase()] = p
        }
      }
      setPositionProtections(nextProtMap)
      setSelectedBotId(null)
      setActiveCustomEtfId(null)
      setManageEtfIntent(null)
      setSettingsOpen(false)
      setGlobalDeficitAckOpen(false)
      setDashboard(nextDash)
      setWatchlist(nextWl)
      const nextFirstStock = nextWl.find((w) => !w.is_custom_etf && w.category !== 'custom_etf')?.symbol
      if (isTwAccount(targetId)) {
        setActiveSymbol(nextFirstStock || '2330')
      } else {
        setActiveSymbol(nextFirstStock || 'SMH')
      }
      if (nextAccts?.accounts) {
        setAccounts(nextAccts.accounts)
        setLegacyCredsWarning(Boolean(nextAccts.legacy_credentials_need_assignment))
      }
      if (nextDash.global_live_summary) {
        setGlobalLiveSummary(nextDash.global_live_summary)
      } else if (nextAccts?.global_live_summary) {
        setGlobalLiveSummary(nextAccts.global_live_summary)
      }
      setRefreshKey((k) => k + 1)
      const label = res.account?.label || nextDash.account?.label || targetId
      notify(`已切換至獨立帳號【${label}】（各帳號資金、機器人與憑證完全隔離）`)
    } catch (e) {
      notify(`帳號切換失敗（已保留原帳號畫面）：${(e as Error).message}`)
      throw e
    } finally {
      setSwitchingToAccount(null)
    }
  }

  const handleKillAllLive = async (): Promise<{ ok: boolean; summary: string }> => {
    try {
      const res = await api.killAllAccounts(false)
      await loadAll()
      const errEntries = Object.entries(res.errors || {})
      const failedPersist = res.failed_persist_accounts || []
      const hasFailure =
        res.ok === false ||
        failedPersist.length > 0 ||
        errEntries.length > 0 ||
        (res.total_failed || 0) > 0
      if (hasFailure) {
        const parts: string[] = []
        if (failedPersist.length > 0) {
          parts.push(`急停旗標未成功寫入資料庫：${failedPersist.join('、')}`)
        }
        for (const [aid, emsg] of errEntries) {
          parts.push(`${aid}（${emsg}）`)
        }
        const detail =
          parts.length > 0
            ? parts.join('；')
            : `撤單失敗 ${res.total_failed} 筆，請立即登入券商 App 手動確認`
        const summaryMsg = `跨帳號緊急全停部分失敗（已撤 ${res.total_cancelled}、確認中 ${res.total_cancel_pending}、失敗 ${res.total_failed}）— ${detail}`
        setKillErrorBanner(`⚠️ ${summaryMsg}`)
        notify(`⚠️ 跨帳號全停有異常（失敗 ${res.total_failed} 筆），請查看紅色警示明細！`)
        return { ok: false, summary: summaryMsg }
      } else {
        const summaryMsg = `已啟動跨帳號緊急全停（所有券商帳號）：已撤 ${res.total_cancelled} 筆、確認中 ${res.total_cancel_pending} 筆、失敗 0 筆`
        setKillErrorBanner(null)
        notify(summaryMsg)
        return { ok: true, summary: summaryMsg }
      }
    } catch (e) {
      const emsg = (e as Error).message
      setKillErrorBanner(
        `⚠️ 跨帳號緊急全停請求失敗：${emsg} — 請立即登入各券商 App（永豐大戶投／IBKR）手動確認所有在途委託！`
      )
      notify(`跨帳號全停失敗：${emsg}`)
      throw e
    }
  }

  const handleRetryPersistKill = async (acctId: BrokerType, acctLabel: string) => {
    try {
      // P2-2: Explicit "save kill flag again" action (ALWAYS sends enabled=true, NEVER disables kill!)
      const res = await api.setKillSwitch(true, acctId)
      await loadAll()
      if (res.ok === false || res.kill_switch_persisted === false || res.error) {
        const detail = res.error || '資料庫仍無法寫入急停旗標'
        setKillErrorBanner(`⚠️ 【${acctLabel}】重試寫入急停失敗：${detail}`)
        notify(`⚠️ 【${acctLabel}】重試寫入急停失敗`)
      } else {
        setKillErrorBanner(null)
        notify(`✅ 【${acctLabel}】已成功將急停旗標寫入資料庫（重啟後仍維持急停鎖定）`)
      }
    } catch (e) {
      const emsg = (e as Error).message
      setKillErrorBanner(`⚠️ 【${acctLabel}】重試寫入急停請求失敗：${emsg}`)
      notify(`重試寫入急停失敗：${emsg}`)
    }
  }

  const handleToggleKillSwitch = async () => {
    if (killBusy || killInFlightRef.current) return
    killInFlightRef.current = true
    try {
      const next = currentAccountSummary?.kill_switch_in_memory_only ? true : !settings.kill_switch
      if (!next && isLiveAccount(currentAccountId)) {
        // Triggers that piled up during the halt fire on the first tick after release, so name them up front
        const willBuy = bots.filter((b) => b.status !== 'paused' && getImmediateBuyTranches(b).length > 0)
        // P2-3: Also forecast active Classic Spot Grid bots that will immediately execute initial buy / resting / exit!
        const activeClassicGrids = bots.filter(
          (b) => b.strategy_type === 'classic_grid' && b.status !== 'paused' && !b.is_paused && b.classic_grid
        )
        const queuedCnt = (dashboard.compensation_queue || []).filter((c) => c.status === 'queued').length
        const classicGridImpact =
          activeClassicGrids.length > 0
            ? `\n\n⚠️ 有 ${activeClassicGrids.length} 台執行中普通網格將恢復掛單／保護：${activeClassicGrids
                .map((b) => {
                  const cg = b.classic_grid!
                  const act = cg.exit_active
                    ? '全倉退出清倉'
                    : !b.buy_paused && cg.initial_buy_enabled && !cg.initial_buy_done
                    ? '開單底倉買進＋掛單'
                    : '區間買賣掛單'
                  return `${b.symbol}（${act}）`
                })
                .join('；')}`
            : ''
        const impact =
          (willBuy.length > 0
            ? `\n\n⚠️ 現價已觸及買點，解除後會自動買進：${willBuy
                .map((b) => `${b.symbol} 第 ${getImmediateBuyTranches(b).map((t) => t.index).join('、')} 批`)
                .join('；')}`
            : '') +
          classicGridImpact +
          (queuedCnt > 0 ? `\n\n⚠️ 尚有 ${queuedCnt} 筆開盤補償單排隊中，未逾期者將恢復執行` : '')
        const ok = await dialog.confirm({
          title: '🔴 實盤解除急停確認',
          message: `確定解除【${currentAccountLabel}】帳號急停鎖定？\n解除後實盤機器人與下單功能將立即恢復運作。${impact}`,
          confirmText: '確認解除急停',
          tone: 'danger',
        })
        if (!ok) return
      }
      setKillBusy(true)
      const res = await api.setKillSwitch(next, currentAccountId)
      await loadAll()
      if (next) {
        const hasFailure =
          res.ok === false ||
          res.kill_switch_persisted === false ||
          (res.failed ?? 0) > 0 ||
          Boolean(res.error)
        if (hasFailure) {
          const detail = res.error || `有 ${res.failed ?? 0} 筆撤單失敗`
          setKillErrorBanner(
            `⚠️ 【${currentAccountLabel}】急停異常：${detail}（已撤 ${res.cancelled ?? 0}、確認中 ${res.cancel_pending ?? 0}、失敗 ${res.failed ?? 0}）— 請立即檢查！`
          )
          notify(`⚠️ 【${currentAccountLabel}】急停異常，請查看上方紅色警示！`)
        } else {
          const extra =
            (res.cancelled || 0) + (res.cancel_pending || 0) > 0
              ? `（撤單：已撤 ${res.cancelled ?? 0}、確認中 ${res.cancel_pending ?? 0}）`
              : ''
          notify(`已啟動【${currentAccountLabel}】帳號急停（不影響其他帳號）${extra}`)
        }
      } else {
        notify(`已解除【${currentAccountLabel}】帳號急停`)
      }
    } catch (e) {
      const emsg = (e as Error).message
      if (currentAccountSummary?.kill_switch_in_memory_only || !settings.kill_switch) {
        setKillErrorBanner(
          `⚠️ 【${currentAccountLabel}】帳號急停請求失敗：${emsg} — ${isPaperAccount(currentAccountId) ? '請立即檢查！' : `請立即檢查並於${orderCheckPlace(currentAccountId)}確認掛單！`}`
        )
      }
      notify(`急停切換失敗：${emsg}`)
    } finally {
      setKillBusy(false)
      killInFlightRef.current = false
    }
  }

  const handleToggleColorScheme = async () => {
    try {
      const next = settings.color_scheme === 'us' ? 'tw' : 'us'
      await api.updateSettings({ color_scheme: next }, currentAccountId)
      await loadAll()
      notify(next === 'us' ? '已切換美股配色（綠漲紅跌）' : '已切換台股配色（紅漲綠跌）')
    } catch (e) {
      notify(`切換配色失敗：${(e as Error).message}`)
    }
  }

  const handlePatchPools = async (patch: PoolPatchPayload) => {
    try {
      await api.patchPools(patch, currentAccountId)
      await loadAll()
      notify('三資金池餘額已更新')
    } catch (e) {
      notify(`資金池更新失敗：${(e as Error).message}`)
      await loadAll()
    }
  }

  const handleToggleWatchlist = async (item: {
    symbol: string
    name_zh?: string
    sector?: string
    category?: string
    inWatchlist: boolean
  }) => {
    const acct = currentAccountId
    const sym = item.symbol.trim().toUpperCase()
    if (!sym) return
    const marketLabel = isTwAccount(acct) ? '台股' : '美股'
    try {
      if (item.inWatchlist) {
        await api.removeWatchlistSymbol(sym, acct)
        if (activeAcctRef.current === acct) {
          await loadAll()
        }
        notify(`已將 ${sym} 從${marketLabel}自選移除（同市場所有帳號同步更新）`)
      } else {
        await api.addWatchlistSymbol(
          {
            symbol: sym,
            name_zh: item.name_zh,
            sector: item.sector,
            category: item.category,
          },
          acct
        )
        if (activeAcctRef.current === acct) {
          await loadAll()
        }
        notify(`已將 ${sym} 加入${marketLabel}自選（跨帳號同步並自動訂閱即時報價）`)
      }
    } catch (e) {
      notify(`更新自選清單失敗：${(e as Error).message}`)
      throw e
    }
  }

  const openTradeFor = (sym: string, mode: RightPanelMode, customEtfId?: string | null) => {
    if (customEtfId) {
      if (!isCustomEtfRequestable(currentAccountId, customEtfId)) {
        notify('這檔自組 ETF 已不存在，已為您更新清單')
        void loadAll()
        return
      }
      setActiveCustomEtfId(customEtfId)
      setRightMode(mode)
      setRoute('trade')
      return
    }
    setActiveCustomEtfId(null)
    setActiveSymbol(sym.toUpperCase())
    setRightMode(mode)
    setRoute('trade')
  }

  const handleSelectCustomEtf = (etfId: string | null) => {
    setActiveCustomEtfId(etfId && isCustomEtfRequestable(currentAccountId, etfId) ? etfId : null)
  }

  // Forget a deleted ETF everywhere at once; the trade page falls back to `activeSymbol`
  const handleCustomEtfDeleted = (etfId: string) => {
    setActiveCustomEtfId((cur) => (cur === etfId ? null : cur))
    setManageEtfIntent((cur) => (cur?.id === etfId ? null : cur))
    setDashboard(
      (cur) => cur && { ...cur, custom_etfs: (cur.custom_etfs || []).filter((e) => e.id !== etfId) }
    )
    setWatchlist((cur) => cur.filter((w) => w.custom_etf_id !== etfId))
  }

  const handleDeleteCustomEtf = async (etfId: string): Promise<boolean> => {
    if (deleteCustomEtfInFlightRef.current) return false
    const acct = currentAccountId
    const etf = (dashboard?.custom_etfs || []).find((e) => e.id === etfId)
    if (!etf) {
      notify('找不到該自組 ETF，已為您更新清單')
      void loadAll()
      return false
    }
    if (etf.open_orders_count > 0 || etf.needs_review_count > 0) {
      notify(
        `無法刪除 ${etf.ticker}：尚有 ${etf.open_orders_count} 筆在途委託或 ${etf.needs_review_count} 筆待核對委託，請先至歷史委託結案`
      )
      return false
    }
    deleteCustomEtfInFlightRef.current = true
    try {
      const heldList = etf.constituents.filter((c) => c.shares > 0)
      let transfer = false
      if (heldList.length > 0) {
        const desc = heldList.map((c) => `${c.symbol} ${c.shares}股`).join('、')
        const okTransfer = await dialog.confirm({
          title: '刪除自組 ETF 並轉移持股',
          message:
            `自組 ETF ${etf.ticker} 目前仍持有成分股（${desc}）。\n\n` +
            `按「確認刪除並轉移」將刪除 ETF 並把所有持股與成本自動轉入「手動現股持倉」繼續追蹤；\n` +
            `按「取消」保留 ETF（您可先點「賣出 ETF 100%」清倉）。`,
          confirmText: '確認刪除並轉移',
          tone: 'danger',
        })
        if (!okTransfer) return false
        transfer = true
      } else {
        const ok = await dialog.confirm({
          title: '刪除自組 ETF',
          message: `確定刪除自組 ETF「$${etf.ticker} ${etf.name}」？`,
          confirmText: '確認刪除',
          tone: 'danger',
        })
        if (!ok) return false
      }
      if (activeAcctRef.current !== acct) return false
      setDeletingCustomEtfId(etf.id)
      beginCustomEtfDelete(acct, etf.id)
      let deleted = false
      try {
        await api.deleteCustomETF(etf.id, transfer, acct)
        deleted = true
        endCustomEtfDelete(acct, etf.id, true)
        if (activeAcctRef.current === acct) {
          handleCustomEtfDeleted(etf.id)
        }
        notify(
          transfer
            ? `已刪除 $${etf.ticker}，持股已安全轉入手動現股持倉`
            : `已刪除自組 ETF $${etf.ticker}`
        )
        if (activeAcctRef.current === acct) {
          await loadAll()
        }
        return true
      } catch (e) {
        notify(`刪除失敗：${(e as Error).message}`)
        if (!deleted && activeAcctRef.current === acct) {
          await loadAll()
        }
        return false
      } finally {
        if (!deleted) endCustomEtfDelete(acct, etf.id, false)
        setDeletingCustomEtfId(null)
      }
    } finally {
      deleteCustomEtfInFlightRef.current = false
    }
  }

  const handleManageCustomEtf = (etfId: string) => {
    manageEtfSeqRef.current += 1
    setManageEtfIntent({ id: etfId, seq: manageEtfSeqRef.current, openEditor: true })
    setRoute('etf')
  }

  const mobileTabs: { id: AppRoute; label: string; icon: typeof Flame; badge?: number }[] = [
    { id: 'home', label: '首頁', icon: Flame },
    { id: 'markets', label: '行情', icon: BarChart3 },
    { id: 'bots', label: '機器人', icon: Bot },
    { id: 'trade', label: '交易', icon: ArrowLeftRight },
    { id: 'wallet', label: '錢包', icon: Wallet },
  ]

  return (
    <div className="min-h-screen w-full max-w-full overflow-x-clip bg-[#08090B] text-[#EAECEF]">
      {/* ========== MOBILE COMPACT TOP HEADER (P2-7: sticky top-0 with own pt-safe ABOVE banners so it never slides under status bar!) ========== */}
      {!isDesktop && route !== 'home' && (
        <header className="pt-safe sticky top-0 z-30 border-b border-[#22252C] bg-[#121316]">
          <div className="flex h-12 items-center justify-between px-3.5">
            <div className="flex items-center gap-2">
              <span className="text-sm font-bold text-white">
                {route === 'etf'
                  ? '自組 ETF'
                  : mobileTabs.find((t) => t.id === route)?.label}
              </span>
              <AccountSwitcher
                compact
                currentAccountId={currentAccountId}
                currentLabel={currentAccountLabel}
                accounts={accounts}
                globalLiveSummary={dashboard.global_live_summary ?? globalLiveSummary}
                fxRate={summary.usd_twd_rate || 32.5}
                hideBalance={hideBalance}
                onSwitchAccount={handleSwitchAccount}
                onKillAllLive={handleKillAllLive}
              />
            </div>
            <div className="flex items-center gap-1.5">
              <button
                type="button"
                disabled={killBusy}
                onClick={handleToggleKillSwitch}
                className={`rounded-lg px-2 py-1 text-[11px] font-bold disabled:opacity-50 ${
                  settings.kill_switch
                    ? 'bg-[#F23645] text-white'
                    : 'bg-[#1B1D22] text-[#848E9C]'
                }`}
              >
                {killBusy ? '處理中' : settings.kill_switch ? '急停中' : '急停'}
              </button>
              <button
                type="button"
                onClick={() => setSettingsOpen(true)}
                className="rounded-lg bg-[#1B1D22] p-1.5 text-[#B7BDC6]"
              >
                <Settings className="h-4 w-4" />
              </button>
            </div>
          </div>
        </header>
      )}
      {!isDesktop && route === 'home' && <div className="pt-safe" />}

      {/* ========== DESKTOP 48px PIONEX TOP NAVBAR (Images 1, 2, 3 — NO LEFT SIDEBAR!) ========== */}
      <header className="sticky top-0 z-30 hidden h-12 items-center justify-between border-b border-[#22252C] bg-[#121316] px-4 lg:flex">
        {/* Left: Brand Logo + Top Navigation */}
        <div className="flex items-center gap-6">
          <button
            type="button"
            onClick={() => setRoute('trade')}
            className="flex items-center gap-2"
          >
            <img src="/icon-192.png" alt="GridTrader" className="h-7 w-7 rounded-md" />
            <span className="text-base font-bold tracking-tight text-white">
              Grid<span className="text-[#F96A24]">Trader</span>
            </span>
          </button>

          <nav className="flex items-center gap-1 text-xs font-semibold">
            {(
              [
                ['trade', '交易終端'],
                ['etf', '自組 ETF'],
                ['markets', '行情'],
                ['wallet', '錢包與帳本'],
              ] as const
            ).map(([id, label]) => (
              <button
                key={id}
                type="button"
                onClick={() => {
                  if (id === 'markets') setMarketsInitialTab('watchlist')
                  setRoute(id)
                }}
                className={`inline-flex items-center gap-1.5 rounded-md px-3 py-1.5 transition ${
                  effectiveDesktopRoute === id
                    ? 'text-[#F96A24]'
                    : 'text-[#EAECEF] hover:bg-[#1B1D22] hover:text-white'
                }`}
              >
                {label}
                {id === 'etf' && (summary.custom_etfs_count ?? 0) > 0 && (
                  <span className="rounded bg-[#F96A24]/20 px-1.5 py-0.5 font-mono-num text-[10px] font-bold text-[#F96A24]">
                    {summary.custom_etfs_count}
                  </span>
                )}
              </button>
            ))}
          </nav>
        </div>

        {/* Right: Session Pill, Broker Pill, Quick Holdings/Cash, Bell, Color, Kill Switch, Settings */}
        <div className="flex items-center gap-2 text-xs">
          {dashboard.market_session && (
            <span
              className={`inline-flex items-center gap-1.5 rounded px-2 py-1 text-[11px] font-medium ${
                dashboard.market_session.can_execute_rth_now
                  ? 'bg-[#00B578]/15 text-[#00B578]'
                  : 'bg-amber-500/12 text-amber-300'
              }`}
              title={
                currentIsTw
                  ? `台北 ${dashboard.market_session.tw_time_str}｜交易時段 ${dashboard.market_session.rth_hours_tw}`
                  : `美東 ${dashboard.market_session.et_time_str}｜正規盤 ${dashboard.market_session.rth_hours_tw}`
              }
            >
              <span
                className={`h-1.5 w-1.5 rounded-full ${
                  dashboard.market_session.can_execute_rth_now
                    ? 'bg-[#00B578]'
                    : 'bg-amber-400'
                }`}
              />
              {dashboard.market_session.can_execute_rth_now
                ? sessionTradingLabel(currentIsTw ? 'TW' : 'US', dashboard.market_session)
                : `${dashboard.market_session.session === 'weekend' ? '週末休市' : '非交易時段'} · ${
                    dashboard.market_session.next_rth_exec_tw
                  } ${offHoursActionSuffix(currentIsTw ? 'TW' : 'US')}`}
            </span>
          )}

          <div className="hidden items-center gap-3 rounded-md bg-[#1B1D22] px-3 py-1 font-mono-num text-[11px] xl:flex">
            <button
              type="button"
              onClick={() => setHideBalance((v) => !v)}
              className="text-[#848E9C] hover:text-white"
              title={hideBalance ? '顯示資產金額' : '隱藏資產金額'}
            >
              {hideBalance ? <EyeOff className="h-3.5 w-3.5" /> : <Eye className="h-3.5 w-3.5" />}
            </button>
            <span className="text-[#848E9C]">
              持倉{' '}
              <strong className="text-white">
                {hideBalance ? '••••' : fmtMoney(summary.total_holdings_value_usd, currentCurrency, 0)}
              </strong>
            </span>
            <span className="text-[#2B2F36]">|</span>
            <span className="text-[#848E9C]">
              可用現金{' '}
              <strong className="text-[#00B578]">
                {hideBalance ? '••••' : fmtMoney(summary.available_broker_cash_usd, currentCurrency, 0)}
              </strong>
            </span>
          </div>

          <AccountSwitcher
            currentAccountId={currentAccountId}
            currentLabel={currentAccountLabel}
            accounts={accounts}
            globalLiveSummary={dashboard.global_live_summary ?? globalLiveSummary}
            fxRate={summary.usd_twd_rate || 32.5}
            hideBalance={hideBalance}
            onSwitchAccount={handleSwitchAccount}
            onKillAllLive={handleKillAllLive}
          />

          <button
            type="button"
            onClick={handleToggleColorScheme}
            className="rounded-md border border-[#2B2F36] bg-[#1B1D22] px-2 py-1 text-[11px] font-medium text-[#EAECEF] hover:border-[#F96A24]"
            title="切換美股/台股漲跌配色"
          >
            {settings.color_scheme === 'us' ? '綠漲' : '紅漲'}
          </button>

          <button
            type="button"
            disabled={killBusy}
            onClick={handleToggleKillSwitch}
            className={`inline-flex items-center gap-1 rounded-md px-2.5 py-1 text-[11px] font-bold transition disabled:opacity-50 ${
              settings.kill_switch
                ? 'bg-[#F23645] text-white'
                : 'border border-[#2B2F36] bg-[#1B1D22] text-[#B7BDC6] hover:border-[#F23645] hover:text-[#F23645]'
            }`}
          >
            {settings.kill_switch ? (
              <>
                <ShieldAlert className="h-3.5 w-3.5" /> {killBusy ? '處理中...' : '急停中'}
              </>
            ) : (
              <>
                <Power className="h-3.5 w-3.5" /> {killBusy ? '處理中...' : '急停'}
              </>
            )}
          </button>

          <button
            type="button"
            onClick={() => loadAll()}
            className="inline-flex items-center gap-1 rounded-md px-1.5 py-1 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
            title={lastUpdatedAt ? `上次同步 ${lastUpdatedAt}（點擊刷新）` : '刷新'}
          >
            <RefreshCw className="h-3.5 w-3.5" />
            {lastUpdatedAt && (
              <span className="hidden font-mono-num text-[10px] 2xl:inline">
                {lastUpdatedAt}
              </span>
            )}
          </button>

          <button
            type="button"
            onClick={() => setSettingsOpen(true)}
            className="rounded-md p-1.5 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
            title={isPaperAccount(currentAccountId) ? '帳號與系統設定' : currentAccountId === 'ibkr' ? 'IBKR 帳號與系統設定' : '永豐憑證與系統設定'}
          >
            <Settings className="h-4 w-4" />
          </button>
        </div>
      </header>

      {/* ========== LIVE REAL-MONEY WARNING BANNER / BACKGROUND PROTECTION NOTICE ========== */}
      {isLive && (
        <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#F23645]/45 bg-[#2A1014] px-3.5 py-1.5 text-[11px] font-semibold text-[#FF8A93]">
          <div className="flex items-center gap-2">
            <span className="h-2 w-2 animate-pulse rounded-full bg-[#F23645]" />
            <span>
              目前操作帳號：【{currentAccountLabel}】
              {currentIsTw ? '真實資金永豐台股 S 帳戶' : '真實資金永豐美股 H 帳戶'} · 獨立帳本{' '}
              <span className="font-mono-num opacity-85">
                {dashboard.account?.db_file || `grid_trader_${currentAccountId}.db`}
              </span>
            </span>
          </div>
          <span className="text-[10px] text-[#FF8A93]/80">
            模擬調價已永久封鎖 · 與模擬盤完全隔離
          </span>
        </div>
      )}
      {!isLive && backgroundProtectedAccounts.length > 0 && (
        <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#00B578]/25 bg-[#0D1A15] px-3.5 py-1 text-[11px] text-[#7BE3B7]">
          <div className="flex items-center gap-1.5">
            <ShieldCheck className="h-3.5 w-3.5 shrink-0 text-[#00B578]" />
            <span>
              背景持續保護中：
              {backgroundProtectedAccounts.map((a) => `【${a.label}】`).join('、')}
              仍由系統持續盯盤、追蹤移動停利與對帳，不因切換檢視【{currentAccountLabel}】而中斷
            </span>
          </div>
        </div>
      )}

      {failed.length > 0 && (
        <div role="status" className="flex flex-wrap items-center justify-between gap-2 border-b border-amber-500/40 bg-amber-950/60 px-3.5 py-2 text-xs text-amber-100">
          <span>{failed.join('、')}更新失敗。這些資料可能已過期，請重試後核對。</span>
          <button type="button" onClick={() => void loadAll()}
            className="inline-flex items-center gap-1 rounded border border-amber-400/40 px-2.5 py-1 font-semibold hover:bg-amber-500/20">
            <RefreshCw className="h-3.5 w-3.5" /> 重試更新
          </button>
        </div>
      )}
      {effectiveDesktopRoute !== 'trade' && reconciliation.showPendingBanner && (
        <div role="status" className="flex flex-wrap items-center justify-between gap-2 border-b border-amber-500/40 bg-amber-950/60 px-3.5 py-2 text-xs text-amber-100">
          <span>{reconciliation.message}</span>
          <button type="button" onClick={() => setRoute('trade')} className="rounded border border-amber-400/40 px-2.5 py-1">
            前往交易頁重新對帳
          </button>
        </div>
      )}

      {dashboard.anti_default_guard?.cash_block_active && (
        <div
          role="status"
          className="flex flex-wrap items-center justify-between gap-2 border-b border-amber-500/45 bg-amber-950/60 px-3.5 py-2 text-xs text-amber-100"
        >
          <span className="min-w-0 flex-1">
            🛡️ <strong>防違約安全閘門保護中：</strong>
            {orderNotice(dashboard.anti_default_guard.cash_block_reason, undefined,
              `交割戶有效可用${currentIsTw ? '台幣' : '美元'}不足或餘額驗證異常，已暫停新買單。`)}
            （賣出與停利不受影響，資金到位或對帳恢復後將自動解鎖）
          </span>
          <div className="flex shrink-0 items-center gap-1.5">
            {shouldShowDeficitAckShortcut({
              isLive: isLiveAccount(currentAccountId),
              cashBlockReason: dashboard.anti_default_guard.cash_block_reason,
              reconCashStatus: dashboard.reconciliation?.cash?.status,
              reconCashDiff:
                dashboard.reconciliation?.cash?.adjusted_diff_usd ??
                dashboard.reconciliation?.cash?.diff_usd ??
                null,
            }) && (
              <button
                type="button"
                onClick={() => setGlobalDeficitAckOpen(true)}
                className="rounded-md bg-[#F96A24] px-2.5 py-1 text-[11px] font-bold text-white hover:bg-[#FF7A38]"
              >
                填寫原因並解除警示
              </button>
            )}
            <button
              type="button"
              onClick={() => setRoute('wallet')}
              className="rounded-md border border-amber-400/40 bg-amber-500/20 px-2.5 py-1 text-[11px] font-semibold text-amber-100 hover:bg-amber-500/35"
            >
              前往資金錢包
            </button>
          </div>
        </div>
      )}
      {!dashboard.anti_default_guard?.cash_block_active &&
        (dashboard.anti_default_guard?.cash_insufficient_orders?.length ?? 0) > 0 && (
        <div
          role="status"
          className="flex flex-wrap items-center justify-between gap-2 border-b border-sky-500/35 bg-sky-950/45 px-3.5 py-2 text-xs text-sky-100"
        >
          <span className="min-w-0 flex-1">
            💡 <strong>單筆買進金額超出目前可用餘額：</strong>
            {orderNotice(
              dashboard.anti_default_guard?.cash_insufficient_orders?.[0]?.reason,
              undefined,
              `部分標的委託需求高於目前可用${currentIsTw ? '台幣' : '美元'}。`
            )}
            （不影響較小金額買單、經典網格與賣出；
            {(dashboard.compensation_queue?.some(
              (c) => c.action === 'BUY' && (c.status === 'queued' || c.status === 'resting_limit')
            ) ?? false)
              ? '已排隊補單將於資金恢復後自動重試，單筆手動買進需重新送出'
              : '機器人監控訊號將在資金恢復後重新評估，單筆手動買進需補齊資金後重新下單'}
            ）
          </span>
        </div>
      )}

      {legacyCredsWarning && (
        <div className="flex flex-wrap items-center justify-between gap-2 border-b border-amber-500/35 bg-amber-950/50 px-3.5 py-1.5 text-[11px] text-amber-200">
          <span>
            ⚠️ 偵測到升級前於紙上模擬模式填寫的永豐 Shioaji 憑證：為確保模擬／實盤完全隔離，請切換至「永豐模擬」或「永豐實盤」帳號並重新填入對應憑證。
          </span>
        </div>
      )}

      {/* R2 P3-11: Prominent ledger corruption alert across ALL accounts (manual_positions / bots / custom_etfs) */}
      {(dashboard.reconciliation?.corrupt_manual_positions_warning ||
        dashboard.reconciliation?.corrupt_custom_etfs_warning ||
        (dashboard.reconciliation?.corrupt_bots_count ?? 0) > 0) && (
        <div
          role="alert"
          className="flex flex-wrap items-center justify-between gap-2 border-b border-[#F23645]/60 bg-[#361015] px-3.5 py-2 text-xs text-[#FFD5D8]"
        >
          <div className="space-y-0.5">
            {dashboard.reconciliation?.corrupt_manual_positions_warning && (
              <div>🚨 {orderNotice(dashboard.reconciliation.corrupt_manual_positions_warning)}</div>
            )}
            {dashboard.reconciliation?.corrupt_custom_etfs_warning && (
              <div>🚨 {orderNotice(dashboard.reconciliation.corrupt_custom_etfs_warning)}</div>
            )}
            {(dashboard.reconciliation?.corrupt_bots_count ?? 0) > 0 && (
              <div>
                🚨 偵測到 {dashboard.reconciliation?.corrupt_bots_count} 筆機器人帳本資料異常未計入淨值，原始資料已保留未覆寫，請檢查資料庫。
              </div>
            )}
          </div>
        </div>
      )}

      {/* P1-4: Main-screen persistent alert banner whenever ANY monitored account (e.g. Live) is unhealthy! */}
      {unhealthyMonitoredAccounts.length > 0 && (
        <div
          role="alert"
          className="flex flex-wrap items-center justify-between gap-2 border-b-2 border-[#F23645] bg-[#361015] px-3.5 py-2 text-xs font-bold text-[#FFD5D8]"
        >
          <div className="flex min-w-0 flex-1 items-start gap-2">
            <ShieldAlert className="mt-0.5 h-4 w-4 shrink-0 animate-pulse text-[#FF5C6C]" />
            <div className="space-y-0.5">
              <div>
                🚨 背景監控異常警示：
                {unhealthyMonitoredAccounts
                  .map(
                    (a) =>
                      `【${a.label}（${a.summary_error ? '帳本資料異常' : formatMonitorStatusZh(a.monitor_status)}）】`
                  )
                  .join('、')}
                監控受阻，移動停利／自動補單可能暫停，請立即檢查！
              </div>
              <div className="text-[11px] font-normal text-[#FF9CA4]">
                {unhealthyMonitoredAccounts
                  .map(
                    (a) =>
                      `${a.label}：${orderNotice(a.summary_error || a.monitor_last_error, undefined, formatMonitorStatusZh(a.monitor_status)).slice(0, 120)}`
                  )
                  .join(' ｜ ')}
              </div>
            </div>
          </div>
          <button
            type="button"
            onClick={() => loadAll()}
            className="inline-flex shrink-0 items-center gap-1 rounded border border-[#FF6B77]/50 bg-[#F23645]/25 px-2.5 py-1 text-[11px] font-semibold text-white hover:bg-[#F23645]/45"
          >
            <RefreshCw className="h-3 w-3" /> 重新檢查
          </button>
        </div>
      )}

      {/* P1-10: Persistent Unknown-Order Warning Banner (backed by sessionStorage, survives reconnects/remounts!) */}
      {unknownOrderAlerts.length > 0 && (
        <div
          role="alert"
          className="flex flex-wrap items-center justify-between gap-2 border-b-2 border-amber-400 bg-[#3B1E08] px-3.5 py-2 text-xs font-bold text-amber-100"
        >
          <div className="flex min-w-0 flex-1 items-start gap-2">
            <ShieldAlert className="mt-0.5 h-4 w-4 shrink-0 text-amber-300" />
            <div className="space-y-0.5">
              <div>
                ⚠️ 委託結果不明，請先檢查{orderCheckPlaceForAccounts(unknownOrderAlerts.map((u) => u.accountId))}，切勿重複送單！
              </div>
              <div className="text-[11px] font-normal text-amber-200/90">
                {unknownOrderAlerts
                  .map((u) => `${unknownOrderLabel(u)}${u.reason ? `（${orderNotice(u.reason)}）` : ''}`)
                  .join('｜')}
              </div>
            </div>
          </div>
          <button
            type="button"
            onClick={() => {
              dismissUnknownOrderAlerts()
              setUnknownOrderAlerts([])
            }}
            className="inline-flex shrink-0 items-center gap-1 rounded border border-amber-300/60 bg-amber-500/25 px-2.5 py-1 text-[11px] font-semibold text-amber-100 hover:bg-amber-500/40"
          >
            <Check className="h-3.5 w-3.5" /> 我已核對確認，解除警示
          </button>
        </div>
      )}

      {/* P1-5: Persistent global red emergency banner whenever current account OR any background Live account has Kill Switch active (visible on ALL routes incl. mobile home!) */}
      {(settings.kill_switch || backgroundKilledLiveAccounts.length > 0) && (
        <div
          role="alert"
          data-testid="global-kill-switch-banner"
          className="flex flex-wrap items-center justify-between gap-2 border-b-2 border-[#F23645] bg-[#3B0D14] px-3.5 py-2 text-xs font-bold text-[#FFD5D8]"
        >
          <div className="flex min-w-0 flex-1 items-start gap-2">
            <ShieldAlert className="mt-0.5 h-4 w-4 shrink-0 animate-pulse text-[#FF5C6C]" />
            <div className="space-y-0.5">
              {settings.kill_switch && (
                <div>
                  🚨【{currentAccountLabel}】急停鎖定生效中：所有自動下單、機器人與持倉止盈／止損保護皆已暫停！
                </div>
              )}
              {backgroundKilledLiveAccounts.length > 0 && (
                <div className="text-[11px] font-semibold text-[#FF9CA4]">
                  ⚠️ 背景實盤急停中（止損與監控已暫停）：
                  {backgroundKilledLiveAccounts.map((a) => `【${a.label}】`).join('、')}
                </div>
              )}
            </div>
          </div>
          {settings.kill_switch && (
            <button
              type="button"
              disabled={killBusy}
              onClick={handleToggleKillSwitch}
              data-testid="global-kill-switch-release-btn"
              className="inline-flex shrink-0 items-center gap-1 rounded border border-[#FF6B77]/60 bg-[#F23645] px-2.5 py-1 text-[11px] font-bold text-white hover:bg-[#FF4D5C] disabled:opacity-50"
            >
              {killBusy ? '處理中...' : '解除急停'}
            </button>
          )}
        </div>
      )}

      {/* P1-2 / P2-2: Persistent red emergency alert banner for partial/failed kill-switch or memory-only kill latch (NEVER auto-dismisses!) */}
      {(killErrorBanner || accounts.some((a) => a.kill_switch_in_memory_only)) && (
        <div
          role="alert"
          className="flex flex-wrap items-center justify-between gap-2 border-b-2 border-[#F23645] bg-[#3B0D14] px-3.5 py-2 text-xs font-bold text-[#FFD5D8]"
        >
          <div className="flex min-w-0 flex-1 items-start gap-2">
            <ShieldAlert className="mt-0.5 h-4 w-4 shrink-0 text-[#FF5C6C]" />
            <div className="space-y-1">
              {killErrorBanner && <div>{orderNotice(killErrorBanner)}</div>}
              {accounts.some((a) => a.kill_switch_in_memory_only) && (
                <div className="flex flex-wrap items-center gap-2 text-[11px] font-semibold text-[#FF9CA4]">
                  <span>
                    ⚠️ 以下帳號急停目前僅於記憶體緊急鎖定（背景每 10 秒自動重試寫入資料庫，重啟服務前仍會攔截新單）：
                  </span>
                  {accounts
                    .filter((a) => a.kill_switch_in_memory_only)
                    .map((a) => (
                      <button
                        key={a.account_id}
                        type="button"
                        onClick={() => handleRetryPersistKill(a.account_id, a.label)}
                        className="inline-flex items-center gap-1 rounded border border-[#FF6B77]/60 bg-[#F23645] px-2 py-0.5 text-[11px] font-bold text-white hover:bg-[#FF4D5C]"
                      >
                        重新寫入【{a.label}】急停鎖定
                      </button>
                    ))}
                </div>
              )}
            </div>
          </div>
          {killErrorBanner && (
            <button
              type="button"
              onClick={() => setKillErrorBanner(null)}
              className="inline-flex shrink-0 items-center gap-1 rounded border border-[#FF6B77]/50 bg-[#F23645]/25 px-2 py-1 text-[11px] font-semibold text-white hover:bg-[#F23645]/45"
            >
              <X className="h-3.5 w-3.5" /> 已知悉
            </button>
          )}
        </div>
      )}

      {/* Mobile sticky header rendered at top of root container above banners (P2-7) */}

      {/* ========== MAIN VIEW ROUTER (key={currentAccountId} prevents stale form/price carry-over!) ========== */}
      <main className={`min-w-0 max-w-full ${mobileKeyboardOpen ? 'pb-3' : 'pb-20'} lg:pb-2`}>
        {!isDesktop && route === 'home' && (
          <MobileHomeView
            key={currentAccountId}
            dashboard={dashboard}
            globalLiveSummary={dashboard.global_live_summary ?? globalLiveSummary}
            hideBalance={hideBalance}
            onToggleHideBalance={() => setHideBalance((v) => !v)}
            watchlist={watchlist}
            positionProtections={positionProtections}
            colorScheme={settings.color_scheme}
            accounts={accounts}
            currentAccountId={currentAccountId}
            currentAccountLabel={currentAccountLabel}
            onSwitchAccount={handleSwitchAccount}
            onKillAllLive={handleKillAllLive}
            killSwitch={settings.kill_switch}
            killBusy={killBusy}
            onToggleKillSwitch={handleToggleKillSwitch}
            onOpenTrade={openTradeFor}
            onOpenProtection={(sym) => setProtectionModalSymbol(sym.toUpperCase())}
            onOpenScreener={() => {
              setMarketsInitialTab('screener')
              setRoute('markets')
            }}
            onGoBots={() => setRoute('bots')}
            onGoCustomETF={() => setRoute('etf')}
            onDeleteCustomEtf={handleDeleteCustomEtf}
            deletingCustomEtfId={deletingCustomEtfId}
            onGoWallet={() => setRoute('wallet')}
            onOpenSettings={() => setSettingsOpen(true)}
            onRefresh={refreshCurrent}
            onNotify={notify}
          />
        )}

        {(effectiveDesktopRoute === 'trade' || (!isDesktop && route === 'trade')) && (
          <TradingTerminalView
            key={currentAccountId}
            hideBalance={hideBalance}
            feeds={tradingFeeds}
            reviewKeys={reviewKeys}
            dashboard={dashboard}
            watchlist={watchlist}
            positionProtections={positionProtections}
            symbol={activeSymbol}
            liveQuote={!activeCustomEtfId ? liveQuotesBySymbol[activeSymbol.toUpperCase()] ?? null : null}
            liveOrderBooks={!activeCustomEtfId ? liveOrderBooks : undefined}
            activeBookFocus={!activeCustomEtfId ? activeBookFocus : undefined}
            wsConnected={wsConnected}
            onBookFocusReclaimed={handleBookFocusReclaimed}
            activeCustomEtfId={activeCustomEtfId}
            onSymbolChange={(sym) => {
              setActiveCustomEtfId(null)
              setActiveSymbol(sym)
            }}
            onSelectCustomEtf={handleSelectCustomEtf}
            onOpenProtection={(sym) => setProtectionModalSymbol(sym.toUpperCase())}
            onToggleWatchlist={handleToggleWatchlist}
            onOpenScreener={() => setScreenerModalOpen(true)}
            rightMode={rightMode}
            onRightModeChange={setRightMode}
            colorScheme={settings.color_scheme}
            onSelectBotDetail={(b) => setSelectedBotId(b.id)}
            onRefresh={refreshCurrent}
            onOpenWallet={() => setRoute('wallet')}
            onOpenCustomETF={() => setRoute('etf')}
            onManageCustomETF={handleManageCustomEtf}
            onDeleteCustomETF={handleDeleteCustomEtf}
            deletingCustomEtfId={deletingCustomEtfId}
            onNotify={notify}
            refreshKey={refreshKey}
          />
        )}

        {(effectiveDesktopRoute === 'etf' || (!isDesktop && route === 'etf')) && (
          <CustomETFView
            key={currentAccountId}
            dashboard={dashboard}
            colorScheme={settings.color_scheme}
            manageIntent={manageEtfIntent}
            onConsumeManageIntent={() => setManageEtfIntent(null)}
            onEtfDeleted={handleCustomEtfDeleted}
            onRefresh={refreshCurrent}
            onOpenTrade={openTradeFor}
            onNotify={notify}
          />
        )}

        {(effectiveDesktopRoute === 'markets' || (!isDesktop && route === 'markets')) && (
          <MarketsView
            key={currentAccountId}
            accountId={currentAccountId}
            watchlist={watchlist}
            fxRate={summary.usd_twd_rate || 32.5}
            currency={currentCurrency}
            colorScheme={settings.color_scheme}
            initialTab={marketsInitialTab}
            onToggleWatchlist={handleToggleWatchlist}
            onOpenTrade={openTradeFor}
            onOpenCustomETF={() => setRoute('etf')}
            onDeleteCustomETF={handleDeleteCustomEtf}
            deletingCustomEtfId={deletingCustomEtfId}
            onNotify={notify}
          />
        )}

        {!isDesktop && route === 'bots' && (
          <div className="p-3.5">
            <BotsTab
              key={currentAccountId}
              bots={bots}
              accountId={currentAccountId}
              currency={currentCurrency}
              colorScheme={settings.color_scheme}
              onSelectBot={(b) => setSelectedBotId(b.id)}
              onOpenEtf={(b) => openTradeFor(b.symbol, 'bot', b.custom_etf_id)}
              onRefresh={loadAll}
              onNotify={notify}
              onTogglePause={async (id) => {
                const targetBot = bots.find((b) => b.id === id)
                const targetPaused = targetBot ? targetBot.status !== 'paused' : undefined
                if (targetBot && targetPaused !== undefined) {
                  const opts = getTogglePauseConfirm(targetBot, targetPaused, currentCurrency, isPaperAccount(currentAccountId))
                  if (opts && !(await dialog.confirm(opts))) return
                }
                try {
                  await api.toggleBot(id, currentAccountId, targetPaused)
                  await loadAll()
                  if (targetBot) {
                    notify(
                      targetPaused
                        ? `已暫停 ${targetBot.symbol} 機器人`
                        : `已恢復 ${targetBot.symbol} 機器人運行`
                    )
                  }
                } catch (e) {
                  notify(`狀態切換失敗：${(e as Error).message}`)
                }
              }}
              onGoCreate={() => openTradeFor(activeSymbol, 'bot', activeCustomEtfId)}
            />
          </div>
        )}

        {(effectiveDesktopRoute === 'wallet' || (!isDesktop && route === 'wallet')) && (
          <WalletLedgerView
            key={currentAccountId}
            feeds={tradingFeeds}
            dashboard={dashboard}
            globalLiveSummary={dashboard.global_live_summary ?? globalLiveSummary}
            hideBalance={hideBalance}
            onToggleHideBalance={() => setHideBalance((v) => !v)}
            positionProtections={positionProtections}
            colorScheme={settings.color_scheme}
            refreshKey={refreshKey}
            onPatchPools={handlePatchPools}
            onRefresh={refreshCurrent}
            onOpenTrade={openTradeFor}
            onOpenProtection={(sym) => setProtectionModalSymbol(sym.toUpperCase())}
            onOpenCustomETF={() => setRoute('etf')}
            onSwitchAccount={handleSwitchAccount}
            onNotify={notify}
          />
        )}
      </main>

      {/* ========== MOBILE EXACT PIONEX 5-TAB BOTTOM BAR (auto-hides while soft keyboard is open!) ========== */}
      {!mobileKeyboardOpen && (
        <nav className="pb-safe fixed inset-x-0 bottom-0 z-30 border-t border-[#22252C] bg-[#0E1013]/96 backdrop-blur-md lg:hidden">
          <div className="grid grid-cols-5 px-1 pt-1.5">
            {mobileTabs.map((item) => {
              const Icon = item.icon
              const active = route === item.id
              return (
                <button
                  key={item.id}
                  type="button"
                  onClick={() => {
                    if (item.id === 'markets') setMarketsInitialTab('watchlist')
                    setRoute(item.id)
                  }}
                  className={`relative flex flex-col items-center gap-0.5 py-1 text-[10px] font-medium transition ${
                    active ? 'text-[#F96A24]' : 'text-[#848E9C]'
                  }`}
                >
                  <div className="relative">
                    <Icon className="h-5 w-5" />
                    {item.badge ? (
                      <span className="absolute -right-2 -top-1 flex h-4 min-w-4 items-center justify-center rounded-full bg-[#F96A24] px-1 font-mono-num text-[9px] font-bold text-white">
                        {item.badge}
                      </span>
                    ) : null}
                  </div>
                  <span>{item.label}</span>
                </button>
              )
            })}
          </div>
        </nav>
      )}

      {/* Modals */}
      {selectedBot && (
        <BotDetailModal
          key={`${currentAccountId}:${selectedBot.id}`}
          bot={selectedBot}
          compensationQueue={dashboard.compensation_queue}
          accountId={currentAccountId}
          isPaperMode={isPaperAccount(currentAccountId)}
          colorScheme={settings.color_scheme}
          onClose={() => setSelectedBotId(null)}
          onRefresh={loadAll}
          onNotify={notify}
        />
      )}

      {protectionModalSymbol && (
        <PositionProtectionModal
          open={Boolean(protectionModalSymbol)}
          position={
            (dashboard.manual_positions || []).find(
              (p) => p.symbol.toUpperCase() === protectionModalSymbol
            ) || null
          }
          plan={positionProtections[protectionModalSymbol] || null}
          accountId={currentAccountId}
          currency={currentCurrency}
          colorScheme={settings.color_scheme}
          livePrice={liveQuotesBySymbol[protectionModalSymbol]?.quote.price ?? null}
          onClose={() => setProtectionModalSymbol(null)}
          onSaved={async (savedPlan) => {
            const savedAcct = currentAccountId
            const savedSym = protectionModalSymbol
            if (!savedSym || activeAcctRef.current !== savedAcct) return
            setPositionProtections((prev) => {
              const next = { ...prev }
              if (savedPlan && savedPlan.rules.length > 0) {
                next[savedSym] = savedPlan
              } else {
                delete next[savedSym]
              }
              return next
            })
            await loadAll()
          }}
          onNotify={notify}
        />
      )}

      {screenerModalOpen && (
        <StockScreenerModal
          open={screenerModalOpen}
          onClose={() => setScreenerModalOpen(false)}
          accountId={currentAccountId}
          currency={currentCurrency}
          colorScheme={settings.color_scheme}
          watchlistSymbols={watchlist.filter((w) => !w.is_custom_etf).map((w) => w.symbol.toUpperCase())}
          onToggleWatchlist={handleToggleWatchlist}
          onOpenTrade={(sym, mode) => openTradeFor(sym, mode, null)}
          onNotify={notify}
        />
      )}

      {settingsOpen && (
        <SettingsModal
          key={currentAccountId}
          settings={settings}
          broker={broker}
          account={dashboard.account}
          accounts={accounts}
          antiDefaultGuard={dashboard.anti_default_guard}
          onClose={() => setSettingsOpen(false)}
          onRefresh={loadAll}
          onNotify={notify}
          onOpenServerConnect={() => setServerConnectMode('switch')}
          onPinChanged={() => setConnEpoch((e) => e + 1)}
        />
      )}

      {isLiveAccount(currentAccountId) && (
        <CashDeficitAckModal
          open={globalDeficitAckOpen}
          onClose={() => setGlobalDeficitAckOpen(false)}
          accountId={currentAccountId}
          accountLabel={currentAccountLabel}
          currency={currentCurrency}
          hideBalance={hideBalance}
          skimmedPool={dashboard.pools.skimmed_cash_pool_usd}
          brokerCash={brokerCashForReview(dashboard.reconciliation)}
          localExpected={dashboard.reconciliation?.cash?.local_expected_broker_usd ?? null}
          diffAmount={
            dashboard.reconciliation?.cash?.adjusted_diff_usd ??
            dashboard.reconciliation?.cash?.diff_usd ??
            null
          }
          twT0Unconfirmed={Boolean(currentIsTw && dashboard.reconciliation?.cash?.tw_t0_debit_unconfirmed)}
          twT0PendingAmount={dashboard.reconciliation?.cash?.tw_t0_pending_amount_twd ?? null}
          twT0PendingSide={dashboard.reconciliation?.cash?.tw_t0_pending_side ?? ''}
          onRefresh={loadAll}
          onAcknowledged={async (res) => {
            await refreshCurrent(res.reconciliation)
            notify(hideBalance ? '已完成資金短少核對' : res.message)
          }}
        />
      )}

      {/* P0-1: Blocking safety curtain during account switch OR if pinned tab account ever diverges from rendered dashboard */}
      {(switchingToAccount ||
        (getSelectedAccountId() && currentAccountId !== getSelectedAccountId())) && (
        <div className="fixed inset-0 z-[60] flex flex-col items-center justify-center gap-3 bg-[#08090B]/90 backdrop-blur-sm">
          <RefreshCw className="h-7 w-7 animate-spin text-[#F96A24]" />
          <p className="text-sm font-bold text-white">
            正在安全切換獨立帳號並同步帳本...
          </p>
          <p className="text-xs text-[#848E9C]">
            完成載入前已鎖定操作畫面，防止跨帳號誤送委託
          </p>
        </div>
      )}

      {toast &&
        typeof document !== 'undefined' &&
        createPortal(
          <div className="pointer-events-none fixed bottom-20 left-1/2 z-[110] w-[90%] max-w-md -translate-x-1/2 rounded-xl border border-[#F96A24]/45 bg-[#16181D] px-4 py-2.5 text-center text-xs font-medium text-white shadow-2xl lg:bottom-6">
            {toast}
          </div>,
          document.body
        )}
    </div>
  )
}
