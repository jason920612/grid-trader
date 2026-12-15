import { orderCheckPlace } from './utils/marketCopy'
import type {
  AccountsResponse,
  AccountSummary,
  AcknowledgeCashDeficitResult,
  BipartisanETFTheme,
  BotItem,
  BotManualOrderResult,
  BrokerType,
  CashflowEntry,
  ChartDrawingItem,
  ClassicGridAiRequest,
  ClassicGridAiResult,
  ClassicGridCreatePayload,
  ClassicGridEditPayload,
  ClassicGridEditPreviewResult,
  ClassicGridEditResult,
  ClassicGridPreviewPayload,
  ClassicGridPreviewResult,
  CustomETFItem,
  CustomETFKBarResponse,
  CustomETFTradePreview,
  CustomETFTradeResult,
  DashboardSnapshot,
  ExtractGridProfitResult,
  KBarRangeKey,
  OrderBookSnapshot,
  OrderRecord,
  PoolAllocation,
  PoolPatchPayload,
  PositionProtectionPlan,
  PositionProtectionSavePayload,
  PreviewResult,
  Quote,
  SafeWithdrawableInfo,
  ScreenerMeta,
  ScreenerQueryParams,
  ScreenerResponse,
  SettingsPatchPayload,
  SymbolKBarResponse,
  SpotPreviewResult,
  TerminalWorkspaceConfig,
  TifType,
  WatchlistItem,
} from './types'

const PIN_STORAGE_KEY = 'grid_trader_access_pin'
const SESSION_TOKEN_STORAGE_KEY = 'grid_trader_session_token'
const SERVER_URL_STORAGE_KEY = 'grid_trader_server_url'
const SERVER_HISTORY_STORAGE_KEY = 'grid_trader_server_history'
const ACCOUNT_STORAGE_KEY = 'grid_trader_account_id'
const VALID_ACCOUNT_IDS: readonly BrokerType[] = [
  'paper',
  'shioaji_sim',
  'shioaji_live',
  'ibkr',
  'paper_tw',
  'shioaji_tw_sim',
  'shioaji_tw_live',
]

function _readInitialAccountId(): BrokerType | '' {
  if (typeof window === 'undefined') return ''
  try {
    // Prefer tab-isolated sessionStorage first; fall back to localStorage ONLY on fresh tab boot
    const raw = (
      sessionStorage.getItem(ACCOUNT_STORAGE_KEY) ||
      localStorage.getItem(ACCOUNT_STORAGE_KEY) ||
      ''
    ).trim() as BrokerType
    if (VALID_ACCOUNT_IDS.includes(raw)) {
      sessionStorage.setItem(ACCOUNT_STORAGE_KEY, raw)
      return raw
    }
  } catch {
    // ignore storage errors
  }
  return ''
}

// Per-tab pinned account ID: NEVER silently overwritten by another browser tab's localStorage write!
let _tabAccountId: BrokerType | '' = _readInitialAccountId()

// P2-4 / P2-7: Per-tab pinned server URL with EXPLICIT same-origin marker so changing server in Tab 1
// NEVER silently redirects a same-origin Tab 2 after refresh!
const SAME_ORIGIN_SERVER_MARKER = '__SAME_ORIGIN__'

function _readInitialServerUrl(): string {
  if (typeof window === 'undefined') return ''
  try {
    const sessRaw = sessionStorage.getItem(SERVER_URL_STORAGE_KEY)
    if (sessRaw !== null) {
      return sessRaw === SAME_ORIGIN_SERVER_MARKER ? '' : sessRaw.trim()
    }
    const localRaw = (localStorage.getItem(SERVER_URL_STORAGE_KEY) || '').trim()
    // Pin this tab immediately (including explicit same-origin marker when empty!)
    sessionStorage.setItem(SERVER_URL_STORAGE_KEY, localRaw || SAME_ORIGIN_SERVER_MARKER)
    return localRaw
  } catch {
    return ''
  }
}

let _tabServerUrl: string = _readInitialServerUrl()

export function getSelectedAccountId(): BrokerType | '' {
  return _tabAccountId
}

export function setSelectedAccountId(accountId: BrokerType | '', clearGlobalDefault = false): void {
  _tabAccountId = accountId && VALID_ACCOUNT_IDS.includes(accountId) ? accountId : ''
  try {
    if (_tabAccountId) {
      sessionStorage.setItem(ACCOUNT_STORAGE_KEY, _tabAccountId)
      localStorage.setItem(ACCOUNT_STORAGE_KEY, _tabAccountId)
    } else {
      sessionStorage.removeItem(ACCOUNT_STORAGE_KEY)
      if (clearGlobalDefault) {
        localStorage.removeItem(ACCOUNT_STORAGE_KEY)
      }
    }
  } catch {
    // ignore storage errors
  }
}

declare global {
  interface Window {
    Capacitor?: {
      isNativePlatform?: () => boolean
      getPlatform?: () => string
    }
  }
}

export function isNativeApp(): boolean {
  if (typeof window === 'undefined') return false
  try {
    if (window.Capacitor?.isNativePlatform?.()) return true
  } catch {
    // ignore
  }
  return window.location.protocol === 'capacitor:' || window.location.protocol === 'file:'
}

export function isRemoteHostedOrigin(): boolean {
  if (typeof window === 'undefined') return false
  const h = window.location.hostname
  return (
    (window.location.protocol === 'https:' || window.location.protocol === 'http:') &&
    h !== 'localhost' &&
    h !== '127.0.0.1' &&
    h !== ''
  )
}

export function needsExplicitServerUrl(): boolean {
  return isNativeApp() && !isRemoteHostedOrigin() && !getServerUrl()
}

function normalizeServerUrl(raw: string): string {
  let clean = raw.trim()
  if (!clean) return ''
  // Remove trailing slashes
  clean = clean.replace(/\/+$/, '')
  if (!/^https?:\/\//i.test(clean)) {
    const isLocalIp =
      /^(localhost|127\.|10\.|192\.168\.|172\.(1[6-9]|2\d|3[01])\.|100\.)/i.test(clean)
    clean = `${isLocalIp ? 'http' : 'https'}://${clean}`
  }
  return clean
}

export function getServerUrl(): string {
  return _tabServerUrl
}

export function getSavedServerHistory(): string[] {
  try {
    const raw = localStorage.getItem(SERVER_HISTORY_STORAGE_KEY)
    if (!raw) return []
    const parsed = JSON.parse(raw)
    return Array.isArray(parsed) ? parsed.filter((x) => typeof x === 'string' && x) : []
  } catch {
    return []
  }
}

export function setServerUrl(rawUrl: string): string {
  const prevUrl = getServerUrl()
  const norm = normalizeServerUrl(rawUrl)
  _tabServerUrl = norm
  if (norm !== prevUrl) {
    clearLegacySavedPin()
    setSavedSessionToken('')
    // P2-7: Clear BOTH sessionStorage AND localStorage account preference on server switch
    // so reloading before first load can NEVER open a different server directly on Live!
    setSelectedAccountId('', true)
  }
  try {
    if (norm) {
      sessionStorage.setItem(SERVER_URL_STORAGE_KEY, norm)
      localStorage.setItem(SERVER_URL_STORAGE_KEY, norm)
      const prev = getSavedServerHistory().filter((u) => u !== norm)
      const next = [norm, ...prev].slice(0, 5)
      localStorage.setItem(SERVER_HISTORY_STORAGE_KEY, JSON.stringify(next))
    } else {
      // P2-4: Keep explicit same-origin marker in sessionStorage so refresh stays pinned to same-origin!
      sessionStorage.setItem(SERVER_URL_STORAGE_KEY, SAME_ORIGIN_SERVER_MARKER)
      localStorage.removeItem(SERVER_URL_STORAGE_KEY)
    }
  } catch {
    // ignore storage errors
  }
  return norm
}

export function removeServerFromHistory(url: string): string[] {
  const next = getSavedServerHistory().filter((u) => u !== url)
  localStorage.setItem(SERVER_HISTORY_STORAGE_KEY, JSON.stringify(next))
  return next
}

function buildApiUrl(path: string): string {
  const base = getServerUrl()
  if (!base) return path
  const suffix = path.startsWith('/') ? path : `/${path}`
  return `${base}${suffix}`
}

export function buildWsUrl(ticket?: string): string {
  const base = getServerUrl()
  const qs = ticket ? `?ticket=${encodeURIComponent(ticket)}` : ''
  if (base) {
    const wsBase = base.replace(/^https:\/\//i, 'wss://').replace(/^http:\/\//i, 'ws://')
    return `${wsBase}/ws${qs}`
  }
  const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:'
  return `${proto}//${window.location.host}/ws${qs}`
}

export function getSavedPin(): string {
  return localStorage.getItem(PIN_STORAGE_KEY) || ''
}

export function clearLegacySavedPin(): void {
  try {
    localStorage.removeItem(PIN_STORAGE_KEY)
  } catch {
    // ignore storage errors
  }
}

export function setSavedPin(pin: string): void {
  // P1-05: NEVER persist plaintext master PIN into localStorage. Auth stays on 30-day revocable X-Session-Token.
  clearLegacySavedPin()
  if (!pin) {
    localStorage.removeItem(SESSION_TOKEN_STORAGE_KEY)
  }
}

function getSavedSessionToken(): string {
  return localStorage.getItem(SESSION_TOKEN_STORAGE_KEY) || ''
}

export function setSavedSessionToken(token: string): void {
  if (token) {
    localStorage.setItem(SESSION_TOKEN_STORAGE_KEY, token)
  } else {
    localStorage.removeItem(SESSION_TOKEN_STORAGE_KEY)
  }
}

export async function testServerConnection(
  rawUrl: string,
  pin?: string
): Promise<{
  ok: boolean
  normalizedUrl: string
  hasPin: boolean
  brokerType?: string
  pinValid?: boolean
  sessionToken?: string
  error?: string
}> {
  const normalizedUrl = normalizeServerUrl(rawUrl)
  if (!normalizedUrl) {
    return { ok: false, normalizedUrl: '', hasPin: false, error: '請輸入伺服器網址' }
  }

  const controller = new AbortController()
  const timer = setTimeout(() => controller.abort(), 9000)
  try {
    const res = await fetch(`${normalizedUrl}/api/health`, {
      method: 'GET',
      signal: controller.signal,
    })
    if (!res.ok) {
      return {
        ok: false,
        normalizedUrl,
        hasPin: false,
        error: `伺服器回應異常 (HTTP ${res.status})，請確認電腦端 GridTrader 與 Tunnel 已啟動`,
      }
    }
    const data = (await res.json()) as {
      status?: string
      app?: string
      has_pin?: boolean
      broker_type?: string
    }
    // Allow connecting to a valid GridTrader server even if one background monitor is degraded
    if (data.app !== 'GridTrader' || (data.status !== 'ok' && data.status !== 'degraded')) {
      return {
        ok: false,
        normalizedUrl,
        hasPin: false,
        error: '目標網址不是有效的 GridTrader 伺服器',
      }
    }

    const hasPin = Boolean(data.has_pin)
    if (hasPin && pin && pin.trim()) {
      const verifyRes = await fetch(`${normalizedUrl}/api/auth/verify`, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ pin: pin.trim() }),
        signal: controller.signal,
      })
      if (!verifyRes.ok) {
        return {
          ok: false,
          normalizedUrl,
          hasPin: true,
          brokerType: data.broker_type,
          pinValid: false,
          error: '已連上伺服器，但 PIN 碼錯誤',
        }
      }
      let sessionToken: string | undefined
      try {
        const vData = (await verifyRes.json()) as { session_token?: string }
        if (vData.session_token) {
          sessionToken = vData.session_token
        }
      } catch {
        // ignore JSON parse failure
      }
      return {
        ok: true,
        normalizedUrl,
        hasPin: true,
        brokerType: data.broker_type,
        pinValid: true,
        sessionToken,
      }
    }

    return {
      ok: true,
      normalizedUrl,
      hasPin,
      brokerType: data.broker_type,
      pinValid: !hasPin,
    }
  } catch (err) {
    const msg = (err as Error).name === 'AbortError'
      ? '連線逾時（9 秒），請確認網址正確且電腦端已啟動服務'
      : '無法連線至伺服器，請確認網路與 HTTPS 網址是否有效'
    return { ok: false, normalizedUrl, hasPin: false, error: msg }
  } finally {
    clearTimeout(timer)
  }
}

export function createIdempotencyKey(prefix = 'req'): string {
  try {
    if (typeof crypto !== 'undefined' && typeof crypto.randomUUID === 'function') {
      return `${prefix}-${crypto.randomUUID()}`
    }
  } catch {
    // fallback below
  }
  const rnd = Math.random().toString(36).slice(2, 12)
  return `${prefix}-${Date.now().toString(36)}-${rnd}`
}

function buildAuthHeaders(
  accountIdOverride?: BrokerType,
  extra?: Record<string, string>
): Record<string, string> {
  const headers: Record<string, string> = { ...(extra || {}) }
  const sessionToken = getSavedSessionToken()
  if (sessionToken) {
    headers['X-Session-Token'] = sessionToken
    // P1-05: Never send plaintext X-Access-Pin alongside X-Session-Token; scrub any legacy stored PIN.
    if (getSavedPin()) clearLegacySavedPin()
  } else {
    const legacyPin = getSavedPin()
    if (legacyPin) {
      headers['X-Access-Pin'] = legacyPin
    }
  }
  const effectiveAcct = accountIdOverride || _tabAccountId
  if (effectiveAcct && !headers['X-Account-Id']) {
    headers['X-Account-Id'] = effectiveAcct
  }
  return headers
}

async function request<T>(
  path: string,
  init?: RequestInit,
  accountIdOverride?: BrokerType
): Promise<T> {
  if (needsExplicitServerUrl()) {
    throw new Error('NO_SERVER_URL')
  }

  const headers = buildAuthHeaders(accountIdOverride, {
    'Content-Type': 'application/json',
    ...((init?.headers as Record<string, string>) || {}),
  })

  let res: Response
  const method = (init?.method || 'GET').toUpperCase()
  const isOrderOrBotMutation =
    (method === 'POST' &&
      (path === '/api/spot/order' ||
        path === '/api/bots' ||
        path === '/api/bots/classic-grid' ||
        /^\/api\/bots\/[^/]+\/manual-order$/.test(path) ||
        /^\/api\/bots\/[^/]+\/extract-profit$/.test(path) ||
        /^\/api\/custom-etfs\/[^/]+\/trade$/.test(path))) ||
    (method === 'PUT' && /^\/api\/bots\/[^/]+\/classic-grid$/.test(path))
  const timeoutMs =
    path.startsWith('/api/accounts/kill-all') ||
    path.startsWith('/api/kill-switch') ||
    path.startsWith('/api/broker/') ||
    isOrderOrBotMutation
      ? 30000
      : 20000
  const controller = new AbortController()
  const timer = setTimeout(() => controller.abort(), timeoutMs)
  // A caller's signal cancels early but never replaces the timeout
  const callerSignal = init?.signal
  const abortFromCaller = () => controller.abort()
  if (callerSignal?.aborted) controller.abort()
  callerSignal?.addEventListener('abort', abortFromCaller)
  try {
    res = await fetch(buildApiUrl(path), {
      ...init,
      headers,
      signal: controller.signal,
    })
  } catch (err) {
    if ((err as Error)?.name === 'AbortError') {
      if (isOrderOrBotMutation) {
        // P0-1 / P1-11: NEVER tell the user to blindly retry an order/bot mutation after timeout!
        const outErr = new Error(
          `委託結果不明（送單／建單回應逾時，切勿重複送單！請先檢查${orderCheckPlace(accountIdOverride || _tabAccountId || null)}確認是否已成立）`
        ) as ApiRequestError
        outErr.orderOutcome = 'unknown'
        outErr.isAmbiguousOrder = true
        throw outErr
      }
      if (method !== 'GET') {
        throw new Error('操作逾時（請先重新整理確認目前狀態，切勿盲目重複送出）')
      }
      throw new Error('讀取逾時（該帳號連線較慢，不影響其他帳號），請稍後重新整理')
    }
    if (isOrderOrBotMutation) {
      // P1-11: Network drops during order submission have UNKNOWN outcome — NEVER report as definite failure!
      const outErr = new Error(
        `委託結果不明（連線中斷，切勿重複送單！請先檢查${orderCheckPlace(accountIdOverride || _tabAccountId || null)}確認是否已成立）`
      ) as ApiRequestError
      outErr.orderOutcome = 'unknown'
      outErr.isAmbiguousOrder = true
      throw outErr
    }
    throw new Error('NETWORK_UNREACHABLE')
  } finally {
    clearTimeout(timer)
    callerSignal?.removeEventListener('abort', abortFromCaller)
  }

  if (res.status === 401) {
    clearLegacySavedPin()
    setSavedSessionToken('')
    throw new Error('UNAUTHORIZED_PIN')
  }
  // P2-1: If server re-hashed the same PIN (new salt) and signaled stale session while PIN succeeded,
  // immediately clear stale token and exchange for a fresh persistent session!
  if (res.headers.get('X-Session-Invalid') === '1' && path !== '/api/auth/session') {
    setSavedSessionToken('')
    void ensureDeviceSession(true)
  }
  if (!res.ok) {
    let msg = `HTTP ${res.status}`
    try {
      const err = await res.json()
      if (typeof err.detail === 'string' && err.detail) {
        msg = err.detail
      } else if (Array.isArray(err.detail) && err.detail.length > 0) {
        const parts = err.detail
          .map((item: { msg?: unknown } | string) =>
            typeof item === 'string' ? item : typeof item?.msg === 'string' ? item.msg : ''
          )
          .filter(Boolean)
        if (parts.length > 0) msg = parts.join('；')
      }
    } catch {
      // ignore parse failure
    }
    const outcomeHdr = res.headers.get('X-Order-Outcome')
    const isUnknown5xx = isOrderOrBotMutation && res.status >= 500
    if (isUnknown5xx && !msg.includes('不明')) {
      msg = `委託結果不明（伺服器回應 ${msg}），切勿重複送單！請先檢查${orderCheckPlace(accountIdOverride || _tabAccountId || null)}確認是否已成立`
    }
    const outErr = new Error(msg) as ApiRequestError
    outErr.status = res.status
    if (outcomeHdr) {
      outErr.orderOutcome = outcomeHdr
    } else if (isUnknown5xx) {
      outErr.orderOutcome = 'unknown'
    }
    if (
      outErr.orderOutcome === 'unknown' ||
      isUnknown5xx ||
      (isOrderOrBotMutation && (msg.includes('不明') || msg.includes('待對帳')))
    ) {
      outErr.isAmbiguousOrder = true
    }
    throw outErr
  }
  return res.json() as Promise<T>
}

interface ApiRequestError extends Error {
  status?: number
  orderOutcome?: string
  isAmbiguousOrder?: boolean
}

let _sessionExchangePromise: Promise<void> | null = null

export function isDefiniteRejectionError(err: unknown): boolean {
  const e = err as ApiRequestError | undefined
  if (!e || (e.status !== 400 && e.status !== 422)) return false
  if (e.orderOutcome === 'unknown' || e.isAmbiguousOrder) return false
  const msg = String(e.message || '')
  if (msg.includes('不明') || msg.includes('待對帳')) return false
  return true
}

export function isAmbiguousOrderError(err: unknown): boolean {
  const e = err as ApiRequestError | undefined
  if (!e) return false
  if (e.isAmbiguousOrder || e.orderOutcome === 'unknown') return true
  if (typeof e.status === 'number' && e.status >= 500) return true
  const msg = String(e.message || '')
  return (
    msg.includes('不明') ||
    msg.includes('待對帳') ||
    msg.includes('逾時') ||
    msg === 'NETWORK_UNREACHABLE'
  )
}

// P1-10: Persist unresolved order idempotency keys & unknown-outcome alerts in sessionStorage
// so unmounting RightTradePanel / CustomETFView / ServerConnectScreen NEVER drops a live order's key or warning!
const PENDING_ORDERS_STORAGE_KEY = 'gridtrader_pending_orders_v1'
export const UNKNOWN_ORDER_EVENT = 'gridtrader:unknown-order-changed'

export interface PendingOrderRecord {
  kind: 'spot' | 'bot' | 'manual_bot' | 'etf'
  accountId: string
  sig: string
  key: string
  summary: string
  unknownAlert: boolean
  reason?: string
  createdAt: number
}

function _readPendingOrders(): PendingOrderRecord[] {
  try {
    const raw = sessionStorage.getItem(PENDING_ORDERS_STORAGE_KEY)
    if (!raw) return []
    const parsed = JSON.parse(raw)
    if (!Array.isArray(parsed)) return []
    const now = Date.now()
    // Expire stale non-unknown entries after 2 hours; keep unknown alerts up to 24 hours until dismissed
    return parsed.filter(
      (r: PendingOrderRecord) =>
        r &&
        typeof r.key === 'string' &&
        typeof r.sig === 'string' &&
        now - Number(r.createdAt || 0) < (r.unknownAlert ? 24 : 2) * 3600 * 1000
    )
  } catch {
    return []
  }
}

function _writePendingOrders(rows: PendingOrderRecord[]): void {
  try {
    sessionStorage.setItem(PENDING_ORDERS_STORAGE_KEY, JSON.stringify(rows.slice(-25)))
  } catch {
    // ignore storage quota errors
  }
  try {
    window.dispatchEvent(new CustomEvent(UNKNOWN_ORDER_EVENT))
  } catch {
    // ignore
  }
}

export function getOrCreatePendingOrderKey(
  kind: PendingOrderRecord['kind'],
  accountId: string,
  sig: string,
  prefix: string,
  summary: string
): string {
  const rows = _readPendingOrders()
  const existing = rows.find((r) => r.kind === kind && r.accountId === accountId && r.sig === sig)
  if (existing) return existing.key
  const key = createIdempotencyKey(prefix)
  rows.push({
    kind,
    accountId,
    sig,
    key,
    summary,
    unknownAlert: false,
    createdAt: Date.now(),
  })
  _writePendingOrders(rows)
  return key
}

export function markPendingOrderUnknown(
  kind: PendingOrderRecord['kind'],
  accountId: string,
  sig: string,
  summary: string,
  reason?: string,
  keyOverride?: string
): void {
  const rows = _readPendingOrders()
  const idx = rows.findIndex((r) => r.kind === kind && r.accountId === accountId && r.sig === sig)
  if (idx >= 0) {
    rows[idx] = {
      ...rows[idx],
      summary: summary || rows[idx].summary,
      unknownAlert: true,
      reason: reason || rows[idx].reason,
      createdAt: Date.now(),
    }
  } else {
    rows.push({
      kind,
      accountId,
      sig,
      key: keyOverride || createIdempotencyKey(kind),
      summary,
      unknownAlert: true,
      reason,
      createdAt: Date.now(),
    })
  }
  _writePendingOrders(rows)
}

export function clearPendingOrderKey(
  kind: PendingOrderRecord['kind'],
  accountId: string,
  sig: string
): void {
  const rows = _readPendingOrders()
  const next = rows.filter((r) => !(r.kind === kind && r.accountId === accountId && r.sig === sig))
  if (next.length !== rows.length) {
    _writePendingOrders(next)
  }
}

export function getUnresolvedUnknownOrders(): PendingOrderRecord[] {
  return _readPendingOrders().filter((r) => r.unknownAlert)
}

export function dismissUnknownOrderAlerts(): void {
  const rows = _readPendingOrders()
  // Clear unknown alerts after user explicitly confirms they verified orders & broker app
  const next = rows.filter((r) => !r.unknownAlert)
  _writePendingOrders(next)
}

const UNCLEAR_ORDER_STATUSES = new Set(['pending_submit', 'unknown', 'needs_review'])

export interface ReconciledUnknownAlert {
  record: PendingOrderRecord
  confirmedStatuses: string[]
}

export function reconcileUnknownOrderAlertsWithOrders(
  accountId: string,
  orders: Array<{ idempotency_key?: string | null; status: string }>
): ReconciledUnknownAlert[] {
  if (!accountId || !Array.isArray(orders) || orders.length === 0) return []
  const now = Date.now()
  const rows = _readPendingOrders()
  const resolved: ReconciledUnknownAlert[] = []
  const next = rows.filter((r) => {
    if (!r.unknownAlert || r.accountId !== accountId || !r.key) return true
    // P2-6: wait >= 15s after marking unknown so an in-flight multi-leg split HTTP call cannot be dismissed after Leg 0 alone.
    if (now - Number(r.createdAt || 0) < 15_000) return true
    const matches = orders.filter(
      (o) => o.idempotency_key === r.key || (typeof o.idempotency_key === 'string' && o.idempotency_key.startsWith(`${r.key}|`))
    )
    if (matches.length === 0) return true
    const allConfirmed = matches.every((o) => !UNCLEAR_ORDER_STATUSES.has(String(o.status || '').toLowerCase()))
    if (!allConfirmed) return true
    const statuses = Array.from(new Set(matches.map((o) => String(o.status || '').toLowerCase())))
    resolved.push({ record: r, confirmedStatuses: statuses })
    return false
  })
  if (resolved.length > 0) {
    _writePendingOrders(next)
  }
  return resolved
}

export function formatReconciledAlertSummary(items: ReconciledUnknownAlert[]): string {
  const statusZh: Record<string, string> = {
    filled: '已成交',
    partially_filled: '部分成交',
    submitted: '已送出',
    cancel_pending: '撤單中',
    cancelled: '已撤銷',
    rejected: '已拒單',
    expired: '已失效',
  }
  return items
    .map((x) => {
      const lbl = x.confirmedStatuses.map((s) => statusZh[s] || s).join('/')
      return `${x.record.summary}（${lbl}）`
    })
    .join('、')
}
const SESSION_RENEW_THRESHOLD_SEC = 7 * 86400

function _parseSessionExpSec(token: string): number {
  const raw = (token || '').trim()
  if (!raw) return 0
  const first = raw.split('.', 1)[0]
  const n = Number(first)
  return Number.isFinite(n) ? n : 0
}

/**
 * P2-4: Automatically upgrade pre-existing saved-PIN devices to a persistent 30-day
 * `X-Session-Token`, AND silently renew tokens when <7 days remain before expiry!
 */
export async function ensureDeviceSession(hasPin: boolean): Promise<void> {
  if (!hasPin) return
  const tok = getSavedSessionToken()
  const nowSec = Math.floor(Date.now() / 1000)
  const expSec = _parseSessionExpSec(tok)
  const needsIssueOrRenew = !tok || expSec <= nowSec + SESSION_RENEW_THRESHOLD_SEC
  if (!needsIssueOrRenew) return
  if (!tok && !getSavedPin()) return
  if (_sessionExchangePromise) return _sessionExchangePromise

  _sessionExchangePromise = (async () => {
    try {
      const res = await request<{ ok: boolean; session_token?: string; expires_at?: number }>(
        '/api/auth/session',
        { method: 'POST' }
      )
      if (res.session_token) {
        setSavedSessionToken(res.session_token)
        clearLegacySavedPin()
      }
    } catch {
      // ignore transient network failures; will retry on next loadAll
    } finally {
      _sessionExchangePromise = null
    }
  })()
  return _sessionExchangePromise
}

export async function downloadLedgerCsv(accountId?: BrokerType): Promise<void> {
  const effectiveAcct = accountId || _tabAccountId
  const headers = buildAuthHeaders(accountId)
  const res = await fetch(buildApiUrl('/api/ledger/export.csv'), { headers })
  if (res.headers.get('X-Session-Invalid') === '1') {
    setSavedSessionToken('')
    void ensureDeviceSession(true)
  }
  if (!res.ok) throw new Error(`匯出失敗 (HTTP ${res.status})`)
  const blob = await res.blob()
  const url = URL.createObjectURL(blob)
  const a = document.createElement('a')
  a.href = url
  a.download = `grid_trader_cashflow_ledger_${effectiveAcct || 'account'}.csv`
  document.body.appendChild(a)
  a.click()
  a.remove()
  setTimeout(() => URL.revokeObjectURL(url), 1000)
}

export const api = {
  verifyPin: async (pin: string) => {
    const res = await request<{ ok: boolean; session_token?: string }>('/api/auth/verify', {
      method: 'POST',
      body: JSON.stringify({ pin }),
    })
    if (res.session_token) {
      setSavedSessionToken(res.session_token)
      clearLegacySavedPin()
    }
    return res
  },
  issueWsTicket: () =>
    request<{ ticket: string }>('/api/auth/ws-ticket', {
      method: 'POST',
    }),
  listAccounts: () => request<AccountsResponse>('/api/accounts'),
  switchAccount: (accountId: BrokerType, confirmLiveSwitch = false) =>
    request<{
      ok: boolean
      active_account_id: BrokerType
      previous_account_id?: BrokerType
      account?: AccountSummary
    }>('/api/accounts/switch', {
      method: 'POST',
      body: JSON.stringify({
        account_id: accountId,
        confirm_live_switch: confirmLiveSwitch,
      }),
    }),
  copyShioajiCredentials: (
    sourceAccountId: BrokerType,
    targetAccountId: BrokerType,
    confirmCrossTier = false
  ) =>
    request<{
      ok: boolean
      source_account_id: BrokerType
      target_account_id: BrokerType
      copied_fields: string[]
      broker?: Record<string, unknown>
    }>(
      '/api/accounts/copy-shioaji-credentials',
      {
        method: 'POST',
        body: JSON.stringify({
          source_account_id: sourceAccountId,
          target_account_id: targetAccountId,
          confirm_cross_tier: confirmCrossTier,
        }),
      },
      targetAccountId
    ),
  killAllAccounts: (includePaper = false) =>
    request<{
      ok: boolean
      include_paper: boolean
      total_cancelled: number
      total_cancel_pending: number
      total_failed: number
      failed_persist_accounts?: string[]
      errors?: Record<string, string>
      accounts: Record<string, unknown>
    }>('/api/accounts/kill-all', {
      method: 'POST',
      body: JSON.stringify({ include_paper: includePaper }),
    }),
  getDashboard: (accountId?: BrokerType) =>
    request<DashboardSnapshot>('/api/dashboard', undefined, accountId),
  getWatchlist: (accountId?: BrokerType) =>
    request<WatchlistItem[]>('/api/watchlist', undefined, accountId),
  getKBars: (symbol: string, days = 120, accountId?: BrokerType, range?: KBarRangeKey) =>
    request<SymbolKBarResponse>(
      `/api/market/kbars/${encodeURIComponent(symbol)}?days=${days}${range ? `&range=${range}` : ''}`,
      undefined,
      accountId
    ),
  getOrderBook: (symbol: string, lot: 'common' | 'odd' = 'common', accountId?: BrokerType) =>
    request<OrderBookSnapshot>(
      `/api/market/orderbook/${encodeURIComponent(symbol)}?lot=${lot}`,
      undefined,
      accountId
    ),
  simulatePrice: (symbol: string, price: number | null, accountId?: BrokerType) =>
    request<{ quote: Quote; events: unknown[]; dashboard: DashboardSnapshot }>(
      '/api/market/simulate',
      {
        method: 'POST',
        body: JSON.stringify({ symbol, price }),
      },
      accountId
    ),
  previewBot: (payload: Record<string, unknown>, accountId?: BrokerType, signal?: AbortSignal) =>
    request<PreviewResult>(
      '/api/bots/preview',
      {
        method: 'POST',
        body: JSON.stringify(payload),
        signal,
      },
      accountId
    ),
  createBot: (
    payload: Record<string, unknown>,
    accountId?: BrokerType,
    idempotencyKey?: string
  ) =>
    request<BotItem>(
      '/api/bots',
      {
        method: 'POST',
        headers: {
          'X-Idempotency-Key': idempotencyKey || createIdempotencyKey('bot'),
        },
        body: JSON.stringify(payload),
      },
      accountId
    ),
  updateBot: (botId: string, payload: Record<string, unknown>, accountId?: BrokerType) =>
    request<BotItem>(
      `/api/bots/${encodeURIComponent(botId)}`,
      {
        method: 'PATCH',
        body: JSON.stringify(payload),
      },
      accountId
    ),
  toggleBot: (botId: string, accountId?: BrokerType, paused?: boolean) =>
    request<BotItem>(
      `/api/bots/${encodeURIComponent(botId)}/toggle`,
      {
        method: 'POST',
        ...(typeof paused === 'boolean' ? { body: JSON.stringify({ paused }) } : {}),
      },
      accountId
    ),
  deleteBot: (botId: string, transferSharesToManual = false, accountId?: BrokerType) =>
    request<{ deleted: boolean }>(
      `/api/bots/${encodeURIComponent(botId)}?transfer_shares_to_manual=${
        transferSharesToManual ? 'true' : 'false'
      }`,
      {
        method: 'DELETE',
      },
      accountId
    ),
  manualOrder: (
    botId: string,
    action: 'BUY' | 'SELL',
    quantity?: number,
    accountId?: BrokerType,
    idempotencyKey?: string,
    basket?: { sell_ratio_pct?: number; budget_usd?: number }
  ) =>
    request<BotManualOrderResult>(
      `/api/bots/${encodeURIComponent(botId)}/manual-order`,
      {
        method: 'POST',
        headers: {
          'X-Idempotency-Key': idempotencyKey || createIdempotencyKey('man'),
        },
        body: JSON.stringify({ action, quantity: quantity ?? null, ...basket }),
      },
      accountId
    ),
  previewSpotOrder: (
    payload: {
      symbol: string
      action: 'BUY' | 'SELL'
      order_type: 'LMT' | 'MKT'
      tif: TifType
      quantity: number
      limit_price?: number | null
      queue_for_open?: boolean
    },
    accountId?: BrokerType,
    signal?: AbortSignal
  ) =>
    request<SpotPreviewResult>(
      '/api/spot/preview',
      {
        method: 'POST',
        body: JSON.stringify(payload),
        signal,
      },
      accountId
    ),
  placeSpotOrder: (
    payload: {
      symbol: string
      action: 'BUY' | 'SELL'
      order_type: 'LMT' | 'MKT'
      tif: TifType
      quantity: number
      limit_price?: number | null
      note?: string
      queue_for_open?: boolean
    },
    accountId?: BrokerType,
    idempotencyKey?: string
  ) =>
    request<Record<string, unknown>>(
      '/api/spot/order',
      {
        method: 'POST',
        headers: {
          'X-Idempotency-Key': idempotencyKey || createIdempotencyKey('spot'),
        },
        body: JSON.stringify(payload),
      },
      accountId
    ),
  cancelCompensation: (compId: string, accountId?: BrokerType) =>
    request<Record<string, unknown>>(
      `/api/compensation/${encodeURIComponent(compId)}/cancel`,
      { method: 'POST' },
      accountId
    ),
  cancelCustomETFCompensations: (etfId: string, accountId?: BrokerType) =>
    request<{ cancelled: number; etf_id: string }>(
      `/api/custom-etfs/${encodeURIComponent(etfId)}/compensations/cancel`,
      { method: 'POST' },
      accountId
    ),
  flushCompensation: (simulateOpen = false, accountId?: BrokerType) =>
    request<{ processed: number; results: unknown[] }>(
      `/api/compensation/flush?simulate_open=${simulateOpen ? 'true' : 'false'}`,
      { method: 'POST' },
      accountId
    ),
  getOrders: (accountId?: BrokerType) =>
    request<OrderRecord[]>('/api/orders', undefined, accountId),
  cancelOrder: (orderId: string, accountId?: BrokerType) =>
    request<{ ok: boolean; status: string; message?: string }>(
      `/api/orders/${encodeURIComponent(orderId)}/cancel`,
      { method: 'POST' },
      accountId
    ),
  resolveReviewOrder: (
    orderId: string,
    payload: {
      action: 'mark_cancelled' | 'mark_filled'
      fill_price?: number
      filled_quantity?: number
      fee_usd?: number
      broker_order_id?: string
      note?: string
    },
    accountId?: BrokerType,
    idempotencyKey?: string
  ) => {
    const headers: Record<string, string> = {}
    if (payload.action === 'mark_filled' || idempotencyKey) {
      headers['X-Idempotency-Key'] = idempotencyKey || createIdempotencyKey('res')
    }
    return request<{ ok: boolean; order: OrderRecord }>(
      `/api/orders/${encodeURIComponent(orderId)}/resolve-review`,
      {
        method: 'POST',
        headers,
        body: JSON.stringify(payload),
      },
      accountId
    )
  },
  reverseManualFill: (orderId: string, note = '', accountId?: BrokerType) =>
    request<{ ok: boolean; order: OrderRecord }>(
      `/api/orders/${encodeURIComponent(orderId)}/reverse-manual-fill`,
      {
        method: 'POST',
        body: JSON.stringify({ note }),
      },
      accountId
    ),
  getLedger: (accountId?: BrokerType) =>
    request<CashflowEntry[]>('/api/ledger', undefined, accountId),
  patchPools: (patch: PoolPatchPayload, accountId?: BrokerType) =>
    request<PoolAllocation>(
      '/api/pools',
      {
        method: 'PATCH',
        body: JSON.stringify(patch),
      },
      accountId
    ),
  syncBrokerBalance: (accountId?: BrokerType, confirmTwT0Settled = false) =>
    request<{
      ok: boolean
      currency: string
      previous_broker_cash_usd: number
      new_broker_cash_usd: number
      broker_available_cash_usd: number
      pending_payable_usd: number
      pools: PoolAllocation
      message: string
    }>(
      '/api/pools/sync-broker-balance',
      {
        method: 'POST',
        ...(confirmTwT0Settled
          ? { body: JSON.stringify({ confirm_tw_t0_settled: true }) }
          : {}),
      },
      accountId
    ),
  withdrawSkimmed: (
    amountUsd: number,
    destination: 'external' | 'emergency' = 'external',
    accountId?: BrokerType,
    idempotencyKey?: string
  ) =>
    request<PoolAllocation>(
      '/api/pools/withdraw-skimmed',
      {
        method: 'POST',
        headers: {
          'X-Idempotency-Key': idempotencyKey || createIdempotencyKey('wd'),
        },
        body: JSON.stringify({ amount_usd: amountUsd, destination }),
      },
      accountId
    ),
  setKillSwitch: (enabled: boolean, accountId?: BrokerType) =>
    request<{
      ok?: boolean
      account_id?: string
      kill_switch: boolean
      kill_switch_persisted?: boolean
      kill_switch_in_memory_latched?: boolean
      cancelled?: number
      cancel_pending?: number
      failed?: number
      error?: string
    }>(
      '/api/kill-switch',
      {
        method: 'POST',
        body: JSON.stringify({ enabled }),
      },
      accountId
    ),
  updateSettings: async (patch: SettingsPatchPayload, accountId?: BrokerType) => {
    const res = await request<{ ok: boolean; broker: unknown; session_token?: string }>(
      '/api/settings',
      {
        method: 'PUT',
        body: JSON.stringify(patch),
      },
      accountId
    )
    if (typeof res.session_token === 'string') {
      setSavedSessionToken(res.session_token)
      clearLegacySavedPin()
    }
    return res
  },
  resetPaperSandbox: (accountId?: BrokerType) =>
    request<{ ok: boolean; message: string }>(
      '/api/paper/reset',
      {
        method: 'POST',
      },
      accountId
    ),
  reconnectBroker: (accountId?: BrokerType) =>
    request<Record<string, unknown>>('/api/broker/reconnect', { method: 'POST' }, accountId),
  syncBroker: (accountId?: BrokerType) =>
    request<{ synced_events: unknown[]; reconciliation: Record<string, unknown> }>(
      '/api/broker/sync',
      { method: 'POST' },
      accountId
    ),
  applyBrokerCashSync: (accountId?: BrokerType, confirmTwT0Settled = false) =>
    request<{
      previous_broker_cash_usd: number
      new_broker_cash_usd: number
      delta_usd: number
      reconciliation: Record<string, unknown>
    }>(
      '/api/broker/apply-cash-sync',
      {
        method: 'POST',
        body: JSON.stringify({ confirm_tw_t0_settled: confirmTwT0Settled }),
      },
      accountId
    ),
  getSafeWithdrawable: (accountId?: BrokerType, refresh = false, signal?: AbortSignal) =>
    request<SafeWithdrawableInfo>(
      `/api/wallet/withdrawable${refresh ? '?refresh=true' : ''}`,
      { signal },
      accountId
    ),
  acknowledgeCashDeficit: (
    payload: {
      reason: string
      reduce_total_capital?: boolean
      deduct_skimmed_first?: boolean
      confirm_tw_t0_settled?: boolean
    },
    accountId?: BrokerType,
    idempotencyKey?: string
  ) =>
    request<AcknowledgeCashDeficitResult>(
      '/api/broker/cash-sync/acknowledge-deficit',
      {
        method: 'POST',
        headers: {
          'X-Idempotency-Key': idempotencyKey || createIdempotencyKey('ackdef'),
        },
        body: JSON.stringify(payload),
      },
      accountId
    ),
  testTelegram: (accountId?: BrokerType) =>
    request<{ ok: boolean; message: string }>(
      '/api/telegram/test',
      { method: 'POST' },
      accountId
    ),
  getCustomETFThemes: (accountId?: BrokerType) =>
    request<BipartisanETFTheme[]>('/api/custom-etfs/themes', undefined, accountId),
  getCustomETFThemeKbars: (
    themeId: string,
    days = 120,
    accountId?: BrokerType,
    range?: KBarRangeKey
  ) =>
    request<CustomETFKBarResponse>(
      `/api/custom-etfs/themes/${encodeURIComponent(themeId)}/kbars?days=${days}${range ? `&range=${range}` : ''}`,
      undefined,
      accountId
    ),
  getCustomETFKbars: (
    etfId: string,
    days = 120,
    accountId?: BrokerType,
    signal?: AbortSignal,
    range?: KBarRangeKey
  ) =>
    request<CustomETFKBarResponse>(
      `/api/custom-etfs/${encodeURIComponent(etfId)}/kbars?days=${days}${range ? `&range=${range}` : ''}`,
      { signal },
      accountId
    ),
  createCustomETF: (
    payload: {
      ticker: string
      name: string
      theme_id?: string
      theme_label?: string
      bipartisan_thesis?: string
      slippage_limit_pct?: number
      constituents: {
        symbol: string
        name_zh?: string
        role?: string
        target_weight_pct: number
      }[]
    },
    accountId?: BrokerType,
    idempotencyKey?: string
  ) =>
    request<CustomETFItem>(
      '/api/custom-etfs',
      {
        method: 'POST',
        headers: {
          'X-Idempotency-Key': idempotencyKey || createIdempotencyKey('etf'),
        },
        body: JSON.stringify(payload),
      },
      accountId
    ),
  updateCustomETF: (
    etfId: string,
    payload: {
      name?: string
      slippage_limit_pct?: number
      constituents?: {
        symbol: string
        name_zh?: string
        role?: string
        target_weight_pct: number
      }[]
      allow_unverified_removal?: boolean
    },
    accountId?: BrokerType
  ) =>
    request<CustomETFItem>(
      `/api/custom-etfs/${encodeURIComponent(etfId)}`,
      {
        method: 'PATCH',
        body: JSON.stringify(payload),
      },
      accountId
    ),
  deleteCustomETF: (
    etfId: string,
    transferSharesToManual = false,
    accountId?: BrokerType
  ) =>
    request<{ deleted: boolean }>(
      `/api/custom-etfs/${encodeURIComponent(etfId)}?transfer_shares_to_manual=${
        transferSharesToManual ? 'true' : 'false'
      }`,
      { method: 'DELETE' },
      accountId
    ),
  previewCustomETFTrade: (
    etfId: string,
    payload: {
      action: 'BUY' | 'SELL' | 'REBALANCE'
      budget_usd?: number
      sell_ratio_pct?: number
      tif?: TifType
      slippage_limit_pct?: number
      note?: string
      queue_for_open?: boolean
    },
    accountId?: BrokerType,
    signal?: AbortSignal
  ) =>
    request<CustomETFTradePreview>(
      `/api/custom-etfs/${encodeURIComponent(etfId)}/preview`,
      {
        method: 'POST',
        signal,
        body: JSON.stringify(payload),
      },
      accountId
    ),
  tradeCustomETF: (
    etfId: string,
    payload: {
      action: 'BUY' | 'SELL' | 'REBALANCE'
      budget_usd?: number
      sell_ratio_pct?: number
      tif?: TifType
      slippage_limit_pct?: number
      note?: string
      queue_for_open?: boolean
    },
    accountId?: BrokerType,
    idempotencyKey?: string
  ) =>
    request<CustomETFTradeResult>(
      `/api/custom-etfs/${encodeURIComponent(etfId)}/trade`,
      {
        method: 'POST',
        headers: {
          'X-Idempotency-Key': idempotencyKey || createIdempotencyKey('etftrade'),
        },
        body: JSON.stringify(payload),
      },
      accountId
    ),
  getPositionProtections: (accountId?: BrokerType) =>
    request<PositionProtectionPlan[]>('/api/position-protections', undefined, accountId),
  savePositionProtections: (
    symbol: string,
    payload: PositionProtectionSavePayload,
    accountId?: BrokerType
  ) =>
    request<PositionProtectionPlan>(
      `/api/position-protections/${encodeURIComponent(symbol)}`,
      {
        method: 'PUT',
        body: JSON.stringify(payload),
      },
      accountId
    ),
  deletePositionProtections: (symbol: string, accountId?: BrokerType, clearHistory = false) =>
    request<{
      ok: boolean
      symbol: string
      removed_active: number
      kept_inflight?: number
      plan?: PositionProtectionPlan
    }>(
      `/api/position-protections/${encodeURIComponent(symbol)}${clearHistory ? '?clear_history=true' : ''}`,
      { method: 'DELETE' },
      accountId
    ),
  addWatchlistSymbol: (
    payload: {
      symbol?: string
      symbols?: string[]
      name_zh?: string
      sector?: string
      category?: string
      note?: string
    },
    accountId?: BrokerType
  ) =>
    request<{
      ok: boolean
      added: Array<{ symbol: string; name_zh: string; sector: string; category: string; builtin: boolean }>
      watchlist_symbols: string[]
    }>(
      '/api/watchlist',
      {
        method: 'POST',
        body: JSON.stringify(payload),
      },
      accountId
    ),
  removeWatchlistSymbol: (symbol: string, accountId?: BrokerType) =>
    request<{
      ok: boolean
      symbol: string
      removed: boolean
      watchlist_symbols: string[]
    }>(
      `/api/watchlist/${encodeURIComponent(symbol)}`,
      { method: 'DELETE' },
      accountId
    ),
  queryScreenerStocks: (
    params: ScreenerQueryParams = {},
    accountId?: BrokerType,
    signal?: AbortSignal
  ) => {
    const qs = new URLSearchParams()
    const put = (k: string, v: string | number | boolean | null | undefined) => {
      if (v === undefined || v === null || v === '') return
      if (typeof v === 'number') {
        if (!Number.isFinite(v)) return
        const txt = Number.isInteger(v) ? String(v) : v.toFixed(6).replace(/\.?0+$/, '')
        qs.set(k, txt === '-0' ? '0' : txt)
        return
      }
      qs.set(k, String(v))
    }
    put('market', params.market)
    put('q', params.q?.trim())
    put('sector', params.sector)
    put('asset_type', params.asset_type && params.asset_type !== 'all' ? params.asset_type : undefined)
    put('preset', params.preset)
    put('only_watchlist', params.only_watchlist ? 'true' : undefined)
    put('pe_min', params.pe_min)
    put('pe_max', params.pe_max)
    put('pb_min', params.pb_min)
    put('pb_max', params.pb_max)
    put('yield_min', params.yield_min)
    put('rev_yoy_min', params.rev_yoy_min)
    put('gross_margin_min', params.gross_margin_min)
    put('roe_min', params.roe_min)
    put('market_cap_min_m', params.market_cap_min_m)
    put('drawdown_max', params.drawdown_max)
    put('change_min', params.change_min)
    put('change_max', params.change_max)
    put('sort_by', params.sort_by)
    put('sort_dir', params.sort_dir)
    put('limit', params.limit)
    put('offset', params.offset)
    const suffix = qs.toString()
    return request<ScreenerResponse>(
      `/api/screener/stocks${suffix ? `?${suffix}` : ''}`,
      { signal },
      accountId
    )
  },
  refreshScreener: (market?: 'US' | 'TW', accountId?: BrokerType) =>
    request<{ ok: boolean; started: boolean; message: string; meta: ScreenerMeta }>(
      `/api/screener/refresh${market ? `?market=${encodeURIComponent(market)}` : ''}`,
      { method: 'POST', body: '{}' },
      accountId
    ),
  // Stage 2: Chart drawings & Terminal layouts persistence (config DB kv_store)
  getChartDrawings: (scopeKey: string) =>
    request<{ key: string; items: ChartDrawingItem[] }>(
      `/api/chart-drawings?key=${encodeURIComponent(scopeKey)}`
    ),
  saveChartDrawings: (scopeKey: string, items: ChartDrawingItem[]) =>
    request<{ key: string; count: number; saved_at: string }>(
      `/api/chart-drawings?key=${encodeURIComponent(scopeKey)}`,
      {
        method: 'PUT',
        body: JSON.stringify({ items }),
      }
    ),
  getTerminalLayouts: () =>
    request<Partial<TerminalWorkspaceConfig>>('/api/terminal-layouts'),
  saveTerminalLayouts: (layout: TerminalWorkspaceConfig) =>
    request<{ status: string; saved_at: string }>('/api/terminal-layouts', {
      method: 'PUT',
      body: JSON.stringify(layout),
    }),
  // Stage 2: Pionex Classic Spot Grid & Profit Extraction
  recommendClassicGrid: (payload: ClassicGridAiRequest, accountId?: BrokerType) =>
    request<ClassicGridAiResult>(
      '/api/bots/classic-grid/ai-recommend',
      { method: 'POST', body: JSON.stringify(payload) },
      accountId
    ),
  previewClassicGrid: (
    payload: ClassicGridPreviewPayload,
    accountId?: BrokerType,
    signal?: AbortSignal
  ) =>
    request<ClassicGridPreviewResult>(
      '/api/bots/classic-grid/preview',
      { method: 'POST', body: JSON.stringify(payload), signal },
      accountId
    ),
  createClassicGridBot: (
    payload: ClassicGridCreatePayload,
    idempotencyKey: string,
    accountId?: BrokerType
  ) =>
    request<{
      bot: BotItem
      plan?: ClassicGridPreviewResult
      idempotent_replay: boolean
      initial_order_unknown?: boolean
      unknown?: boolean
      message?: string
    }>(
      '/api/bots/classic-grid',
      {
        method: 'POST',
        headers: { 'X-Idempotency-Key': idempotencyKey },
        body: JSON.stringify({ ...payload, idempotency_key: idempotencyKey }),
      },
      accountId
    ),
  previewEditClassicGrid: (
    botId: string,
    payload: ClassicGridEditPayload,
    accountId?: BrokerType,
    signal?: AbortSignal
  ) =>
    request<ClassicGridEditPreviewResult>(
      `/api/bots/${encodeURIComponent(botId)}/classic-grid/preview-edit`,
      { method: 'POST', body: JSON.stringify(payload), signal },
      accountId
    ),
  editClassicGrid: (
    botId: string,
    payload: ClassicGridEditPayload,
    idempotencyKey: string,
    accountId?: BrokerType
  ) =>
    request<ClassicGridEditResult>(
      `/api/bots/${encodeURIComponent(botId)}/classic-grid`,
      {
        method: 'PUT',
        headers: { 'X-Idempotency-Key': idempotencyKey },
        body: JSON.stringify({ ...payload, idempotency_key: idempotencyKey }),
      },
      accountId
    ),
  extractGridProfit: (
    botId: string,
    amountUsd: number | null,
    idempotencyKey: string,
    accountId?: BrokerType
  ) =>
    request<ExtractGridProfitResult>(
      `/api/bots/${encodeURIComponent(botId)}/extract-profit`,
      {
        method: 'POST',
        headers: { 'X-Idempotency-Key': idempotencyKey },
        body: JSON.stringify(
          amountUsd != null && amountUsd > 0
            ? { amount_usd: amountUsd, idempotency_key: idempotencyKey }
            : { idempotency_key: idempotencyKey }
        ),
      },
      accountId
    ),
}
