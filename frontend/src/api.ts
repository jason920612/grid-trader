import { orderCheckPlace } from './utils/marketCopy.ts'
import { activeCompStatuses } from './utils/compStatus.ts'
import { etfExecutionState, hasUnresolvedEtfLegs, receiptBatch } from './utils/etfReceipt.ts'
import { compensationIdFromKey, dispatchCompensationId, priorEtfCount, reportedBasket } from './utils/etfPlan.ts'
import { etfCancelOutcome, type EtfCancelResult } from './utils/etfTradeControls.ts'
import { localReviewUnknown, orderNotice, reviewConflictNotice, reviewProcessingNotice, reversalConflictNotice } from './utils/orderNotice.ts'
import { requireReversalRevision, type ReviewRequest, type ReversalRequest } from './utils/orderReview.ts'
import { isAmbiguousOrderError, isProcessingConflict, isSpotOutcomeUnknown, manualOrderIssue, type ApiRequestError } from './utils/requestErrors.ts'
import type {
  AccountReconciliation,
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
  QueuedCompensationOrder,
  Quote,
  SafeWithdrawableInfo,
  ScreenerMeta,
  ScreenerQueryParams,
  ScreenerResponse,
  SettingsPatchPayload,
  SymbolKBarResponse,
  SpotOrderResult,
  SpotPreviewResult,
  SpotSplitExpectation,
  TerminalWorkspaceConfig,
  TifType,
  WatchlistItem,
} from './types'

export { isAmbiguousOrderError, isDefiniteRejectionError, isProcessingConflict } from './utils/requestErrors.ts'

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

const ORDER_REQUEST_TIMEOUT_MS = 30_000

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

  let res: Response | undefined
  let idempotencyState: string | undefined
  const method = (init?.method || 'GET').toUpperCase()
  const etfTrade = method === 'POST' && /^\/api\/custom-etfs\/[^/]+\/trade$/.test(path)
  const isOrderOrBotMutation =
    (method === 'POST' &&
      (path === '/api/spot/order' ||
        path === '/api/bots' ||
        path === '/api/bots/classic-grid' ||
        /^\/api\/bots\/[^/]+\/manual-order$/.test(path) ||
        /^\/api\/bots\/[^/]+\/extract-profit$/.test(path) ||
        etfTrade)) ||
    (method === 'PUT' && /^\/api\/bots\/[^/]+\/classic-grid$/.test(path))
  const isReversal = /^\/api\/orders\/[^/]+\/reverse(?:-manual-fill)?$/.test(path)
  const isLocalReview = isReversal || /^\/api\/orders\/[^/]+\/resolve-review$/.test(path)
  const timeoutMs =
    isLocalReview ||
    path.startsWith('/api/accounts/kill-all') ||
    path.startsWith('/api/kill-switch') ||
    path.startsWith('/api/broker/') ||
    isOrderOrBotMutation
      ? ORDER_REQUEST_TIMEOUT_MS
      : 20000
  const controller = new AbortController()
  // Some transports stop observing the signal once headers arrive. Bound the body promise too.
  const aborted = new Promise<never>((_, reject) => {
    controller.signal.addEventListener('abort', () => reject(controller.signal.reason), { once: true })
  })
  const abort = () => controller.abort()
  const timer = setTimeout(abort, timeoutMs)
  const callerSignal = init?.signal
  if (callerSignal?.aborted) abort()
  callerSignal?.addEventListener('abort', abort)
  const checkPlace = orderCheckPlace(accountIdOverride || _tabAccountId || null)
  let body: unknown
  try {
    res = await Promise.race([
      fetch(buildApiUrl(path), { ...init, headers, signal: controller.signal }),
      aborted,
    ])
    idempotencyState = res.headers.get('X-Idempotency-State')?.trim().toLowerCase()
    const text = await Promise.race([res.text(), aborted])
    try {
      body = JSON.parse(text)
    } catch (error) {
      // A truncated success is not an acknowledgement. Preserve HTTP errors from non-JSON gateways.
      if (res.ok) throw error
      if (res.status === 400 && isOrderOrBotMutation) body = text
    }
  } catch (error) {
    const timedOut = controller.signal.aborted || (error as Error)?.name === 'AbortError'
    if (method === 'GET') {
      if (timedOut) throw new Error('讀取逾時（該帳號連線較慢，不影響其他帳號），請稍後重新整理')
      if (error instanceof SyntaxError) throw new Error('回應資料不完整，請重新整理。')
      throw new Error('NETWORK_UNREACHABLE')
    }
    const reason = timedOut ? '逾時' : error instanceof SyntaxError ? '回應不完整' : '連線中斷'
    const interrupted = { status: res?.status, idempotencyState, orderOutcome: 'unknown', isAmbiguousOrder: true }
    const message = isLocalReview
      ? isProcessingConflict(interrupted) ? reviewProcessingNotice : localReviewUnknown(reason)
      : isOrderOrBotMutation
        ? `委託結果不明（${reason}），切勿重複送單！請先檢查${checkPlace}確認是否已成立。`
        : `操作${reason}，請先重新整理確認目前狀態，切勿重複操作。`
    throw Object.assign(new Error(message), interrupted)
  } finally {
    clearTimeout(timer)
    callerSignal?.removeEventListener('abort', abort)
  }

  const payload = body && typeof body === 'object' && !Array.isArray(body)
    ? body as Record<string, unknown> : undefined
  if (res.status === 401) {
    clearLegacySavedPin()
    setSavedSessionToken('')
    throw Object.assign(new Error('UNAUTHORIZED_PIN'), { status: res.status, payload })
  }
  // Renew a stale session after the server has accepted the PIN.
  if (res.headers.get('X-Session-Invalid') === '1' && path !== '/api/auth/session') {
    setSavedSessionToken('')
    void ensureDeviceSession(true)
  }
  const fields = payload ?? {}
  // Spot renders its own detailed unsent receipt, including saved reservations.
  const unsent = fields.definitely_unsent === true
  if (res.ok && !(isOrderOrBotMutation && path !== '/api/spot/order' && unsent)) {
    // A successful HTTP response can carry a broker warning (including
    // dashboard reconciliation). Only normalize display text, never states.
    for (const item of [fields, fields.broker, fields.reconciliation]) {
      if (item && typeof item === 'object' && 'message' in item && typeof item.message === 'string' &&
        /[\u3400-\u9fff]/.test(item.message) && /[a-zA-Z]/.test(item.message)) {
        item.message = orderNotice(item.message)
      }
    }
    return body as T
  }

  const { detail = typeof body === 'string' ? body : undefined, code, idempotency_state } = fields
  const description = Array.isArray(detail)
    ? detail.map(item => typeof item === 'string' ? item : item?.msg).filter(Boolean).join('；')
    : detail
  let msg = typeof description === 'string' && description ? description : `HTTP ${res.status}`
  const outcome = res.headers.get('X-Order-Outcome')?.trim().toLowerCase()
  // An unresolved leg can return HTTP 400 alongside other legs that have already booked.
  const hasSpotDetails = 'execution_summary' in fields || 'order' in fields || 'split_orders' in fields ||
    'filled_quantity' in fields || 'blocked' in fields || 'partial_failure' in fields || 'compensation' in fields
  const spotResult = path === '/api/spot/order' && (hasSpotDetails || unsent || fields.unknown === true)
    ? body as SpotOrderResult : undefined
  // Classify the original response before translating away transport diagnostics.
  const processing = isProcessingConflict({ status: res.status, idempotencyState, idempotency_state, message: msg })
  if (!idempotencyState && typeof idempotency_state === 'string') idempotencyState = idempotency_state.trim().toLowerCase()
  const uncertainDetail = isAmbiguousOrderError({ message: msg }) || /可能已送出|^(?:order[_ -])?unknown$/i.test(msg.trim())
  const uncertainResponse = res.status >= 500 || res.status === 408 ||
    ((res.status !== 409 || path === '/api/spot/order') && uncertainDetail)
  const emptyEtfResponse = etfTrade && !outcome && !unsent && !description && !fields.event &&
    !fields.cancelled && !fields.planned_count && (!Array.isArray(fields.legs) || !fields.legs.length)
  const unresolvedBasket = /^\/api\/(?:custom-etfs\/[^/]+\/trade|bots\/[^/]+\/manual-order)$/.test(path) &&
    (Array.isArray(fields.legs) || Array.isArray(fields.compensations)) && hasUnresolvedEtfLegs(body as CustomETFTradeResult)
  const unresolvedManualOrder = /^\/api\/bots\/[^/]+\/manual-order$/.test(path) && manualOrderIssue(fields)
  const unknown = processing || outcome === 'unknown' || fields.unknown === true || (spotResult && isSpotOutcomeUnknown(spotResult)) ||
    unresolvedManualOrder || emptyEtfResponse ||
    (isOrderOrBotMutation && (unresolvedBasket || fields.initial_order_unknown === true || fields.event === 'order_unknown' ||
      (typeof fields.unknown_count === 'number' && fields.unknown_count > 0))) ||
    (!unsent && (isOrderOrBotMutation || isLocalReview) && uncertainResponse)
  const definitelyUnsent = unsent && !unknown
  const queueFull = definitelyUnsent && res.status === 503 && !hasSpotDetails &&
    (res.headers.has('Retry-After') || /佇列|queue/i.test(msg))
  if (queueFull) {
    msg = isOrderOrBotMutation ? '寫入佇列忙碌，此筆委託確定未送出，請稍後再試。'
      : isLocalReview ? '本機帳務核對未執行，寫入佇列忙碌，請稍後再試。'
      : '寫入佇列忙碌，本次操作未執行，請稍後再試。'
  } else if (isLocalReview) {
    if (processing) msg = reviewProcessingNotice
    else if (unknown) msg = localReviewUnknown(res.status === 504 || res.status === 408 ? '逾時' : '回應異常')
    else if (res.status === 409) msg = isReversal ? reversalConflictNotice : reviewConflictNotice
    else msg = orderNotice(msg, undefined, '本機帳務核對未完成，請重新整理並核對帳款。')
  } else if (isOrderOrBotMutation && processing) {
    msg = `相同請求仍在處理中，委託結果不明。請先檢查${checkPlace}，切勿重複送單。`
  } else if (isOrderOrBotMutation) {
    msg = definitelyUnsent
      ? '即時委託確定未送至券商。' + orderNotice(msg, undefined, '')
      : orderNotice(msg, undefined, '未取得完整的委託回應，請核對委託與帳款。')
    if (unknown && !msg.includes('不明')) {
      msg = `委託結果不明（${msg}），切勿重複送單！請先檢查${checkPlace}確認是否已成立。`
    }
  } else {
    msg = orderNotice(msg, undefined, method === 'GET'
      ? '暫時無法讀取資料，請稍後重新整理。'
      : '操作未完成，請重新整理並核對最新狀態。')
  }
  const outErr = new Error(msg) as ApiRequestError
  outErr.status = res.status
  if (payload) outErr.payload = payload
  if (typeof code === 'string') outErr.code = code
  if (processing || idempotencyState) outErr.idempotencyState = processing ? 'processing' : idempotencyState
  if (fields.idempotent_replay === true) outErr.idempotentReplay = true
  if (spotResult && !queueFull) outErr.spotResult = unknown ? { ...spotResult, unknown: true } : spotResult
  if (definitelyUnsent) outErr.definitelyUnsent = true
  if (queueFull) outErr.writeQueueFull = true
  if (unknown) outErr.orderOutcome = 'unknown'
  else if (outcome) outErr.orderOutcome = outcome
  if (unknown) outErr.isAmbiguousOrder = true
  throw outErr
}

let _sessionExchangePromise: Promise<void> | null = null

// Submission identity belongs to the tab, independent of the lifetime of any trade panel.
const PENDING_ORDERS_STORAGE_KEY = 'gridtrader_pending_orders_v1'
export const UNKNOWN_ORDER_EVENT = 'gridtrader:unknown-order-changed'

export interface EtfOrderExpectation {
  etfId?: string
  action?: CustomETFTradeResult['action']
  basketId?: string
  intentId?: string
  pendingGapIntent?: boolean
  holdSymbols?: string[]
  unverifiedPlan?: boolean
  resumable?: boolean
  retirementPending?: boolean
  mixedCancellation?: boolean
  plannedCount: number
  // Zero means the basket size is unknown. Only a parent response or manual review can settle it.
  expectedMinChildren: number
  children: { key?: string; symbol?: string; action?: 'BUY' | 'SELL'; quantity?: number; compId?: string; compKey?: string }[]
}

export interface OrderExpectation {
  spotSharesToVerify?: number
  manualSharesToVerify?: number
  manualSplitCount?: number
  manualBotId?: string
  manualAction?: 'BUY' | 'SELL'
  manualSymbol?: string
  // The parent receipt can account for deferred, blocked and unsent shares outside /api/orders.
  spotSharesOutsideOrders?: number
  etf?: EtfOrderExpectation
}

export type OrderExpectationUpdate = (original: Readonly<OrderExpectation>) => OrderExpectation

export interface PendingOrderRecord extends OrderExpectation {
  kind: 'spot' | 'bot' | 'manual_bot' | 'etf'
  accountId: string
  sig: string
  key: string
  summary: string
  unknownAlert: boolean
  reason?: string
  createdAt: number
}

// Only a request in this runtime can still deliver the initial HTTP response.
// A reload loses this set, even when storage still contains the original plan.
const inFlightOrderKeys = new Set<string>()

function pendingOrderStore(getStorage: () => Storage) {
  let rows: PendingOrderRecord[] = []
  let dirty = false
  let snapshot: { storage: Storage; raw: string | null } | undefined

  function persist(next: PendingOrderRecord[]) {
    rows = next
    try {
      const storage = getStorage()
      const raw = JSON.stringify(rows)
      storage.setItem(PENDING_ORDERS_STORAGE_KEY, raw)
      snapshot = { storage, raw }
      dirty = false
    } catch {
      // A subsequent read can still return the snapshot from before this mutation.
      dirty = true
    }
  }

  function read() {
    try {
      const storage = getStorage()
      if (snapshot && snapshot.storage !== storage) {
        snapshot = undefined
        rows = []
        dirty = false
      }
      const raw = storage.getItem(PENDING_ORDERS_STORAGE_KEY)
      if (dirty && (!snapshot || snapshot.raw === raw)) {
        persist(rows)
      } else if (snapshot?.raw !== raw) {
        const parsed = raw === null ? [] : JSON.parse(raw)
        if (Array.isArray(parsed)) {
          rows = parsed.filter(r => r && typeof r.key === 'string' && r.key && typeof r.sig === 'string')
          snapshot = { storage, raw }
          dirty = false
          // Recover before applying any age limit. The App initializer reads this
          // list directly, so do not dispatch a nested event during render.
          let recovered = false
          for (const row of rows) {
            if (!row.unknownAlert && !inFlightOrderKeys.has(row.key)) {
              row.unknownAlert = true
              recovered = true
            }
          }
          if (recovered) persist(rows)
        }
      }
    } catch {
      // Keep the in-memory identities when storage becomes unreadable.
    }
    return rows
  }
  return { read, persist, get rows() { return rows } }
}

// New submissions stay tab-local. Recover any existing localStorage records
// in place so resolving one also retires it in its original store.
const tabOrders = pendingOrderStore(() => sessionStorage)
const localOrders = pendingOrderStore(() => localStorage)

function _readPendingOrders(): PendingOrderRecord[] {
  const tab = tabOrders.read()
  const local = localOrders.read()
  return [...tab, ...local.filter(row => !tab.some(t => t.key === row.key))]
}

function _writePendingOrders(rows: PendingOrderRecord[]): void {
  for (const key of inFlightOrderKeys) {
    if (!rows.some(r => r.key === key && !r.unknownAlert)) inFlightOrderKeys.delete(key)
  }
  const localKeys = new Set(localOrders.rows.map(row => row.key))
  if (localKeys.size) localOrders.persist(rows.filter(row => localKeys.has(row.key)))
  tabOrders.persist(rows.filter(row => !localKeys.has(row.key)))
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
  summary: string,
  expectation: OrderExpectation = {}
): string {
  const rows = _readPendingOrders()
  const existing = rows.find((r) => r.kind === kind && r.accountId === accountId && r.sig === sig)
  if (existing) {
    // Backfill a pre-upgrade spot record without replacing the original plan on retry.
    if (existing.spotSharesToVerify == null && expectation.spotSharesToVerify != null) {
      existing.spotSharesToVerify = expectation.spotSharesToVerify
      _writePendingOrders(rows)
    }
    return existing.key
  }
  const key = createIdempotencyKey(prefix)
  // Register before persistence and synchronous UNKNOWN_ORDER_EVENT listeners.
  inFlightOrderKeys.add(key)
  rows.push({
    ...expectation,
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
  keyOverride?: string,
  expectation: OrderExpectation | number = {},
  update?: OrderExpectationUpdate
): void {
  const rows = _readPendingOrders()
  const idx = rows.findIndex((r) => r.kind === kind && r.accountId === accountId && r.sig === sig)
  const previous = rows[idx]
  if (previous && keyOverride && previous.key !== keyOverride) return
  // A retry can time out after a more informative receipt. Keep that evidence until
  // the server accounts for the original submission or the trader dismisses it.
  const original = {
    ...(typeof expectation === 'number' ? { spotSharesToVerify: expectation } : expectation),
    ...previous,
  }
  const pending: PendingOrderRecord = {
    ...original,
    ...update?.(original),
    kind, accountId, sig,
    key: previous?.key || keyOverride || createIdempotencyKey(kind),
    summary: summary || previous?.summary,
    unknownAlert: true,
    reason: reason || previous?.reason,
    createdAt: previous && (previous.unknownAlert || kind === 'etf') ? previous.createdAt : Date.now(),
  }
  if (previous) rows[idx] = pending
  else rows.push(pending)
  _writePendingOrders(rows)
}

export function clearPendingOrderKey(
  kind: PendingOrderRecord['kind'],
  accountId: string,
  sig: string,
  expectedKey?: string
): void {
  const rows = _readPendingOrders()
  const next = rows.filter((r) => !(r.kind === kind && r.accountId === accountId && r.sig === sig &&
    (!expectedKey || r.key === expectedKey)))
  if (next.length !== rows.length) {
    _writePendingOrders(next)
  }
}

export function getUnresolvedUnknownOrders(): PendingOrderRecord[] {
  return _readPendingOrders().filter((r) => r.unknownAlert)
}

// Cancel and emergency SELL act on the ETF's one resume plan. Capture its
// original key before dispatch so a later submission cannot be cleared.
export function pendingEtfResumeKey(accountId: string, etfId: string) {
  const candidates = getUnresolvedUnknownOrders().filter(r =>
    r.kind === 'etf' && r.accountId === accountId && r.etf?.etfId === etfId)
  const known = candidates.filter(r => r.etf?.resumable)
  if (known.length === 1) return known[0].key
  if (candidates.length === 1) return candidates[0].key
}

export function trackEtfRetirement(accountId: string, key: string) {
  const rows = _readPendingOrders()
  const record = rows.find(r => r.kind === 'etf' && r.unknownAlert && r.accountId === accountId && r.key === key)
  if (!record?.etf) return
  record.etf.retirementPending = true
  record.reason = '已要求取消續送，正在核對原委託，請勿重複送單。'
  _writePendingOrders(rows)
}

export function unknownOrderLabel(record: PendingOrderRecord): string {
  return Date.now() - record.createdAt >= 24 * 3600 * 1000
    ? `${record.summary}（已超過 24 小時，仍在核對，請查閱原交易日的紀錄）`
    : record.summary
}

export function dismissUnknownOrderAlerts(): void {
  const rows = _readPendingOrders()
  // Clear unknown alerts after user explicitly confirms they verified orders & broker app
  const next = rows.filter((r) => !r.unknownAlert)
  _writePendingOrders(next)
}

const confirmedOrderLabels: Record<string, string> = {
  filled: '已成交',
  partially_filled: '部分成交',
  submitted: '已送出',
  cancel_pending: '撤單中',
  cancelled: '已撤銷',
  rejected: '已拒單',
  expired: '已失效',
}

interface OrderEvidence {
  id?: string
  intent_id?: string | null
  action?: string
  etf_trade_action?: string | null
  created_at?: string
  idempotency_key?: string | null
  comp_id?: string | null
  etf_basket_id?: string | null
  custom_etf_id?: string | null
  etf_id?: string | null
  bot_id?: string | null
  leg_type?: string | null
  source?: string
  status: string
  symbol?: string
  quantity?: number
  planned_exec_qty?: number | null
  planned_quantity?: number
  planned_shares?: number
  has_pending_resume?: boolean
  has_cancellable_remainder?: boolean
}

type EtfChild = EtfOrderExpectation['children'][number]

function matchesSubmission(value: string | null | undefined, key: string) {
  return typeof value === 'string' && (value === key || value.startsWith(`${key}|`))
}

function matchesCompensation(child: EtfChild, order: OrderEvidence) {
  if (!child.compId && !child.compKey) return false
  const key = order.idempotency_key
  const id = dispatchCompensationId(order)
  if (child.compId && id) return child.compId === id
  return Boolean(child.compKey && typeof key === 'string' && (key === child.compKey ||
    (key.startsWith(child.compKey) && /^\|(?:twleg\|)?\d+$/.test(key.slice(child.compKey.length)))))
}

function coversEtfBasket(plan: EtfOrderExpectation, orders: Map<string, OrderEvidence>) {
  if (orders.size < plan.expectedMinChildren) return false
  // A tentative symbol list is a minimum check after the live ETF state has
  // ruled out pending work. It never authorizes order-only reconciliation.
  const minimum = plan.mixedCancellation ? plan.expectedMinChildren : plan.plannedCount
  if (plan.unverifiedPlan && (!plan.children.length || plan.children.length < minimum ||
    orders.size < minimum || plan.children.some(child => !child.symbol))) return false
  // Claim each order at most once. A symbol-only split must not consume
  // another leg's exact order or compensation evidence.
  const remaining = new Map(orders)
  function claim(matches: (order: OrderEvidence) => boolean) {
    for (const [key, order] of remaining) {
      if (matches(order)) return remaining.delete(key)
    }
    return false
  }
  for (const child of plan.children) {
    if (!child.key) continue
    const order = remaining.get(child.key)
    if (!order || (child.symbol && order.symbol && child.symbol !== order.symbol)) return false
    if (child.compId && order.comp_id && child.compId !== dispatchCompensationId(order)) return false
    if (child.action && order.action && child.action !== order.action) return false
    remaining.delete(child.key)
  }
  for (const child of plan.children) {
    if (child.key || !(child.compId || child.compKey)) continue
    if (claim(order => matchesCompensation(child, order) &&
      (!child.symbol || !order.symbol || child.symbol === order.symbol))) continue
    // Older feeds may identify the basket and symbol only. Never use that
    // fallback to override a conflicting compensation ID or dispatch key.
    if (!plan.basketId || !child.symbol || child.compKey || !claim(order =>
      order.etf_basket_id === plan.basketId && order.symbol === child.symbol &&
      !order.comp_id && !order.idempotency_key?.startsWith('comp:'))) return false
  }
  for (const child of plan.children) {
    if (child.key || child.compId || child.compKey || !child.symbol) continue
    if (!claim(order => (order.symbol === child.symbol &&
      (!child.action || !order.action || order.action === child.action)) ||
      (!order.symbol && !plan.unverifiedPlan && plan.expectedMinChildren === 1 && orders.size === 1))) return false
  }
  return true
}

// The unsuffixed key can be the board lot of a split. Count each dispatch
// once and compare the whole group with its reservation.
function manualDispatchShares(comp: CompensationEvidence, dispatched: OrderEvidence[]) {
  const lots = new Map<string, number>()
  for (const order of dispatched) {
    const lot = order.idempotency_key || order.id || ''
    if (!order.quantity || !Number.isSafeInteger(order.quantity) || order.quantity <= 0 ||
      (lots.has(lot) && lots.get(lot) !== order.quantity)) return
    lots.set(lot, order.quantity)
  }
  const total = [...lots.values()].reduce((sum, qty) => sum + qty, 0)
  const quantity = comp.planned_exec_qty ?? comp.quantity ?? total
  if (!Number.isSafeInteger(quantity) || quantity <= 0 || (comp.quantity != null && quantity > comp.quantity) ||
      (lots.size && total !== quantity)) return
  return quantity
}

// Both sale reservations cover additional shares. A gap buy replaces the
// rejected attempt. A reservation and its dispatch represent one quantity.
function includeManualCompensations(record: PendingOrderRecord, orders: OrderEvidence[],
  compensations: readonly CompensationEvidence[], matches: Map<string, OrderEvidence>, statuses: Set<string>) {
  const submitted = [...matches.values()]
  const botId = record.manualBotId || submitted.find(o => o.bot_id)?.bot_id
  const action = record.manualAction || submitted.find(o => o.action)?.action
  const symbol = record.manualSymbol || submitted.find(o => o.symbol)?.symbol
  const baskets = new Set(submitted.map(o => o.etf_basket_id).filter(Boolean))
  if (record.etf?.basketId) baskets.add(record.etf.basketId)
  if (baskets.size > 1 || submitted.some(o => (botId && o.bot_id && o.bot_id !== botId) ||
    (action && o.action && o.action !== action) || (!record.etf && symbol && o.symbol && o.symbol !== symbol))) return false

  const sales = [`${record.key}|t1`, `${record.key}|today_rem`, `${record.key}|today`]
  const seen = new Map<string, CompensationEvidence>()
  const relatedBaskets = new Set(baskets)
  const relatedIds = new Set(submitted.map(dispatchCompensationId).filter(Boolean))
  // A trigger can survive a crash after rejection but before the gap is queued.
  const pendingGaps = new Set(record.etf?.pendingGapIntent
    ? submitted.filter(o => o.status === 'rejected').map(o => o.symbol) : [])
  const gaps = new Map<string, number>()
  const dispatchedStatuses = new Set<string>()
  for (const comp of compensations) {
    if ((comp.source && comp.source !== 'bot') || (botId && comp.bot_id && comp.bot_id !== botId) ||
      (action && comp.action && comp.action !== action)) continue
    const sameBasket = comp.etf_basket_id && baskets.has(comp.etf_basket_id)
    let sale: string | undefined
    if (record.etf) {
      if (!comp.symbol || action === 'SELL' || comp.action === 'SELL') continue
      const linked = comp.intent_id ? comp.intent_id === `${record.key}|gap:${comp.symbol}`
        : sameBasket && botId && comp.bot_id === botId
      if (!linked || (comp.etf_basket_id && baskets.size && !sameBasket)) continue
    } else {
      if (action === 'BUY' || comp.action === 'BUY' || (symbol && comp.symbol && comp.symbol !== symbol)) continue
      sale = sales.find(key => comp.intent_id ? comp.intent_id === key :
        matchesSubmission(comp.id, key) || matchesSubmission(comp.id, `comp:${key}`) ||
        comp.idempotency_key === key || comp.etf_basket_id === key)
      if (!sale && !comp.intent_id && (comp.etf_basket_id === record.key || sameBasket)) sale = sales[0]
      if (!sale) continue
    }
    if (unclearCompensation(comp)) return false
    if (comp.symbol) pendingGaps.delete(comp.symbol)
    const id = comp.id || comp.comp_id || sale || comp.intent_id
    if (id) relatedIds.add(id)
    if (comp.etf_basket_id) relatedBaskets.add(comp.etf_basket_id)
    const active = activeCompStatuses.has(comp.status)
    if (!active && comp.status !== 'executed') continue
    if (!id) return false
    const prior = seen.get(id)
    if (prior) {
      if (prior.quantity !== comp.quantity || prior.planned_exec_qty !== comp.planned_exec_qty ||
        prior.status !== comp.status || prior.symbol !== comp.symbol) return false
      continue
    }
    seen.set(id, comp)
    const dispatched = orders.filter(o => dispatchCompensationId(o) === id ||
      compensationIdFromKey(o.idempotency_key) === id || (sale && matchesSubmission(o.idempotency_key, sale)))
    const quantity = manualDispatchShares(comp, dispatched)
    if (quantity == null) return false
    for (const order of dispatched) {
      const keyId = compensationIdFromKey(order.idempotency_key)
      if (unclearOrder(order) || (keyId && keyId !== id) ||
        (order.comp_id && dispatchCompensationId(order) !== id) ||
        (order.bot_id && (botId || comp.bot_id) && order.bot_id !== (botId || comp.bot_id)) ||
        (order.symbol && (comp.symbol || symbol) && order.symbol !== (comp.symbol || symbol)) ||
        (order.action && order.action !== (record.etf ? 'BUY' : 'SELL')) ||
        (order.etf_basket_id && comp.etf_basket_id && order.etf_basket_id !== comp.etf_basket_id)) return false
      matches.delete(order.idempotency_key || order.id || `comp:${order.comp_id}`)
      dispatchedStatuses.add(order.status)
      if (order.etf_basket_id) relatedBaskets.add(order.etf_basket_id)
    }
    const kind = !sale ? 'gap' : sale === sales[0] ? 't1' : 'today'
    statuses.add(`${kind}_${active && !dispatched.length ? 'queued' : 'executed'}`)
    if (kind === 'gap' && comp.symbol) {
      gaps.set(comp.symbol, (gaps.get(comp.symbol) ?? 0) + quantity)
      continue
    }
    matches.set(`reservation:${id}`, { ...comp, quantity })
  }
  // A requeue can cover the quantity before the original broker order
  // settles. Check even rows without a usable child key or quantity.
  if (pendingGaps.size) return false
  if (orders.some(o => unclearOrder(o) && (matchesSubmission(o.idempotency_key, record.key) ||
    relatedIds.has(dispatchCompensationId(o)) || relatedIds.has(compensationIdFromKey(o.idempotency_key)) ||
    (o.etf_basket_id && relatedBaskets.has(o.etf_basket_id))))) return false
  if (gaps.size) {
    // A refill can cover both lots even when history retained just one
    // rejection. Keep its exact child key and add only the uncovered shares.
    let replaced = true
    for (const order of matches.values()) {
      if (order.status !== 'rejected') continue
      if (!order.symbol || !order.quantity || !gaps.has(order.symbol)) {
        replaced = false
        continue
      }
      const left = gaps.get(order.symbol)! - order.quantity
      if (left < 0) replaced = false
      gaps.set(order.symbol, left)
    }
    for (const [symbol, quantity] of gaps) {
      if (quantity > 0) matches.set(`gap:${symbol}`, { symbol, action: 'BUY', quantity, status: 'gap' })
    }
    if (replaced) statuses.delete('rejected')
  }
  for (const status of dispatchedStatuses) statuses.add(status)
  return true
}

function confirmedOrderStatuses(record: PendingOrderRecord, orders: OrderEvidence[],
  compensations: readonly CompensationEvidence[], batch?: EtfBatch): string[] | undefined {
  const plan = record.etf
  if ((record.kind === 'etf' || plan) && (!plan?.expectedMinChildren || !Array.isArray(plan.children))) return
  // Old manual tickets without a plan cannot be settled by an arbitrary child.
  if (record.kind === 'manual_bot' && !plan && !record.manualSharesToVerify) return
  const expectedKeys = new Set(plan?.children.map(child => child.key).filter(Boolean))
  const matches = new Map<string, OrderEvidence>()
  const statuses = new Set<string>()
  for (const order of orders) {
    const key = typeof order.idempotency_key === 'string' ? order.idempotency_key : ''
    const single = key === record.key && (plan?.expectedMinChildren ?? 1) === 1
    const sameBasket = plan?.basketId && order.etf_basket_id === plan.basketId
    const sameComp = plan?.children.some(child => matchesCompensation(child, order))
    const sameBatch = batch?.orders.includes(order)
    if (!key && !sameComp && !((sameBasket || sameBatch) && (order.id || order.comp_id))) continue
    if (!single && !key.startsWith(`${record.key}|`) && !expectedKeys.has(key) && !sameBasket && !sameComp && !sameBatch) continue
    const keyCompId = compensationIdFromKey(key)
    if (plan && keyCompId && order.comp_id && keyCompId !== dispatchCompensationId(order)) return
    const owner = order.custom_etf_id || order.etf_id || order.bot_id
    if (plan?.etfId && owner && owner !== plan.etfId) return
    if (plan?.basketId && order.etf_basket_id && order.etf_basket_id !== plan.basketId) return
    const status = String(order.status).toLowerCase()
    if (!Object.hasOwn(confirmedOrderLabels, status)) return
    if (plan && status === 'cancel_pending') return
    statuses.add(status)
    matches.set(key || order.id || `comp:${order.comp_id}`, order)
  }
  if (record.kind === 'manual_bot' && !includeManualCompensations(record, orders, compensations, matches, statuses)) return
  if (!matches.size || matches.size < (record.manualSplitCount ?? 0)) return
  if (plan) {
    const expected = batch ? executionPlan(plan, batch) : plan
    if (!coversEtfBasket(expected, matches) || (batch && !samePlannedShares(expected, matches))) return
  }
  if (record.kind === 'spot' || record.manualSharesToVerify != null) {
    const requested = record.kind === 'spot' ? record.spotSharesToVerify : record.manualSharesToVerify
    let accounted = record.kind === 'spot' ? record.spotSharesOutsideOrders ?? 0 : 0
    if (!requested || accounted < 0 || accounted >= requested) return
    for (const { quantity } of matches.values()) {
      if (!quantity || !Number.isSafeInteger(quantity) || quantity < 0) return
      accounted += quantity
    }
    if (accounted !== requested) return
  }
  return [...statuses]
}

export interface ReconciledUnknownAlert {
  record: PendingOrderRecord
  confirmedStatuses: string[]
}

type EtfState = Pick<OrderEvidence, 'etf_basket_id' | 'intent_id' | 'idempotency_key'> &
  Pick<CustomETFItem, 'id' | 'has_pending_resume' | 'has_unclear_orders' | 'queued_comps_count' | 'has_cancellable_remainder'> &
  Partial<Pick<CustomETFItem, 'needs_review_count' | 'open_orders_count'>>
type CompensationEvidence = OrderEvidence & { wait_code?: string; resolution_note?: string; order?: OrderEvidence | null }

const compensationLabels: Record<string, string> = {
  queued: '已排隊，可至預約清單取消', processing: '預約處理中', resting_limit: '等待限價',
  executed: '預約已執行', converted_to_signal: '已轉為交易訊號', cancelled_user: '已取消預約',
  cancelled_gap_chase: '已取消預約', cancelled_gap_drop: '已取消預約', expired_unfilled: '預約已失效',
  failed: '預約未完成，請核對歷史委託',
  gap_queued: '已轉自動補買排隊，請勿重複買進',
  gap_executed: '補買預約已執行，請至歷史委託核對成交結果',
  today_queued: '已排隊今日續送賣出', today_executed: '今日續送賣出已執行',
  t1_queued: '已排入次一交易日賣出', t1_executed: '隔日預約已執行',
}

function matchesParent(record: PendingOrderRecord, state: Partial<CustomETFTradeResult>) {
  const plan = record.etf
  if (state.etf_id && plan?.etfId && state.etf_id !== plan.etfId) return false
  if (state.etf?.id && plan?.etfId && state.etf.id !== plan.etfId) return false
  if (state.etf_basket_id && plan?.basketId && state.etf_basket_id !== plan.basketId) return false
  return state.idempotency_key ? state.idempotency_key === record.key
    : state.intent_id ? matchesSubmission(state.intent_id, plan?.intentId || record.key)
    : state.etf_basket_id && state.etf_basket_id === plan?.basketId
}

function matchesEtfIntent(record: PendingOrderRecord, value?: string | null) {
  return matchesSubmission(value, record.key) ||
    Boolean(record.etf?.intentId && matchesSubmission(value, record.etf.intentId))
}

function linkedEtfRow(record: PendingOrderRecord, row: OrderEvidence) {
  return matchesEtfIntent(record, row.intent_id) || matchesSubmission(row.idempotency_key, record.key) ||
    record.etf?.children.some(child => (child.key && child.key === row.idempotency_key) || matchesCompensation(child, row))
}

function unclearOrder(order: OrderEvidence) {
  return !Object.hasOwn(confirmedOrderLabels, order.status) || order.status === 'cancel_pending'
}

function unclearCompensation(comp: CompensationEvidence) {
  return comp.wait_code === 'unknown_reconcile' || comp.wait_code === 'basket_reconcile' ||
    (comp.source === 'custom_etf' && comp.status === 'failed' && !comp.wait_code && comp.resolution_note?.includes('狀態不明')) ||
    (comp.order && unclearOrder(comp.order)) ||
    (!Object.hasOwn(compensationLabels, comp.status) && comp.status !== 'cancelled' && comp.status !== 'expired')
}

function etfOwner(row: OrderEvidence) {
  return row.custom_etf_id || row.etf_id || row.bot_id
}

// An ETF can have many independent submissions. Discover the batch from
// the receipt or a linked row, then follow its compensation dispatches.
function etfBatch(record: PendingOrderRecord, orders: OrderEvidence[], comps: readonly CompensationEvidence[],
  parent?: Partial<CustomETFTradeResult>) {
  const baskets = new Set<string>()
  if (record.etf?.basketId) baskets.add(record.etf.basketId)
  const receipt = parent && receiptBatch(parent)
  if (receipt?.basketId) baskets.add(receipt.basketId)
  const intent = receipt?.intentId
  const direct = (row: OrderEvidence) => linkedEtfRow(record, row) || (intent && matchesSubmission(row.intent_id, intent))
  const linked = new Set<OrderEvidence>()
  for (const row of orders) {
    if (direct(row)) linked.add(row)
  }
  for (const c of comps) {
    if (direct({ ...c, comp_id: c.comp_id || c.id })) linked.add(c)
  }
  for (const row of linked) {
    if (row.etf_basket_id) baskets.add(row.etf_basket_id)
  }
  const belongs = (row: OrderEvidence) => linked.has(row) || Boolean(row.etf_basket_id && baskets.has(row.etf_basket_id))
  const members = comps.filter(belongs)
  const ids = new Set(members.map(c => c.id || c.comp_id).filter(Boolean))
  const dispatched = orders.filter(o => belongs(o) || ids.has(dispatchCompensationId(o)))
  // Immediate orders may carry only the exact submission key or its child key.
  const scoped = Boolean(baskets.size || record.etf?.intentId || intent || linked.size || parent?.idempotency_key)
  return { baskets, linked, scoped, orders: dispatched, comps: members }
}

type EtfBatch = ReturnType<typeof etfBatch>

function etfHasPendingWork(record: PendingOrderRecord, state: EtfState | undefined, batch: EtfBatch,
  orders: OrderEvidence[], compensations: readonly CompensationEvidence[], recovering: boolean) {
  if (batch.baskets.size > 1) return true
  const sameBatch = (state?.etf_basket_id && batch.baskets.has(state.etf_basket_id)) ||
    matchesEtfIntent(record, state?.intent_id) || matchesSubmission(state?.idempotency_key, record.key)
  if ((!batch.scoped || sameBatch) && (state?.has_pending_resume || state?.has_cancellable_remainder)) return true
  const pending = (row: OrderEvidence) => row.has_pending_resume || row.has_cancellable_remainder
  if (batch.orders.some(o => pending(o) || unclearOrder(o)) || batch.comps.some(c =>
    pending(c) || unclearCompensation(c) || (!recovering && activeCompStatuses.has(c.status)))) return true

  const otherBatch = (row: OrderEvidence) => etfOwner(row) === record.etf?.etfId &&
    (row.intent_id ? !matchesEtfIntent(record, row.intent_id) :
      row.etf_basket_id && batch.baskets.size && !batch.baskets.has(row.etf_basket_id))
  if (!state?.has_unclear_orders && !state?.needs_review_count) return false
  if (!batch.scoped) return true
  const other = orders.filter(o => otherBatch(o) && unclearOrder(o))
  if ((state.needs_review_count ?? 0) > other.filter(o => o.status === 'needs_review').length) return true
  return !other.length && !compensations.some(c => otherBatch(c) && unclearCompensation(c))
}

// A smaller observed order alone cannot prove a trim. Use an explicit
// execution plan, or a saved reservation corroborated by its dispatch.
function executionPlan(plan: EtfOrderExpectation, batch: EtfBatch) {
  let children = plan.children
  for (const row of [...batch.comps, ...batch.orders]) {
    const { symbol, action } = row
    if (!symbol || (action !== 'BUY' && action !== 'SELL')) continue
    const lots = children.filter(c => c.symbol === symbol && c.action === action)
    if (!lots.length) continue
    let planned = row.planned_exec_qty ?? row.planned_quantity ?? row.planned_shares
    if (planned == null && plan.unverifiedPlan && lots.length === 1 && row.id &&
        batch.comps.includes(row) && row.status === 'executed' &&
        batch.orders.some(o => dispatchCompensationId(o) === row.id && o.symbol === symbol && o.action === action)) {
      planned = row.quantity
    }
    const total = lots.reduce((sum, c) => sum + (c.quantity ?? 0), 0)
    if (!planned || !Number.isSafeInteger(planned) || planned < 0 || planned >= total) continue
    if (lots.length > 1 && (row.planned_exec_qty == null || lots.some(c => c.key || c.compId || c.compKey))) continue
    children = children.filter(c => !lots.includes(c))
    children.push({ ...lots[0], quantity: planned })
  }
  if (children === plan.children) return plan
  const collapsed = plan.children.length - children.length
  return { ...plan, children, plannedCount: plan.plannedCount - collapsed, expectedMinChildren: plan.expectedMinChildren - collapsed }
}

// Check every symbol and side even on an exact intent match. Only old,
// directly keyed feeds with no size or side information are identity-only.
function samePlannedShares(plan: EtfOrderExpectation, matches: Map<string, OrderEvidence>, infer = false) {
  const rows = [...new Set(matches.values())]
  if (!infer && (!plan.children.some(c => c.quantity != null) ||
    rows.every(r => r.quantity == null && !r.action && r.idempotency_key && !r.intent_id && !r.comp_id))) return true
  const remaining = new Map<string, number>()
  for (const child of plan.children) {
    if (!child.symbol || !child.action || child.quantity == null) {
      if (infer) return false
      continue
    }
    if (!Number.isSafeInteger(child.quantity) || child.quantity <= 0) return false
    const key = `${child.action}|${child.symbol}`
    remaining.set(key, (remaining.get(key) ?? 0) + child.quantity)
  }
  for (const row of rows) {
    if (!infer && plan.unverifiedPlan && row.symbol && plan.holdSymbols?.includes(row.symbol)) continue
    if (!infer && plan.children.some(c => c.symbol === row.symbol && (!c.action || c.quantity == null))) continue
    const side = row.action ?? row.idempotency_key?.match(/\|etf\|[^|]+\|(BUY|SELL)(?:\|\d+)?$/)?.[1]
    const key = `${side}|${row.symbol}`
    const expected = remaining.get(key)
    if (!expected || !row.quantity || !Number.isSafeInteger(row.quantity) || row.quantity < 0 || row.quantity > expected) return false
    if (row.quantity === expected) remaining.delete(key)
    else remaining.set(key, expected - row.quantity)
  }
  return remaining.size === 0
}

// A reload may lose the response that links a reservation to its server
// basket. Prefer an exact link. Otherwise only one newly created basket
// from this submission can qualify, never a collection of historical rows.
function recoveredBasketStatuses(record: PendingOrderRecord, plan: EtfOrderExpectation, live: EtfState,
  orders: OrderEvidence[], comps: readonly CompensationEvidence[], pending: PendingOrderRecord[], batch: EtfBatch) {
  if (!plan.expectedMinChildren || !plan.children.length) return
  const sameAction = (row: OrderEvidence) => (row.action === 'BUY' || row.action === 'SELL') &&
    plan.children.some(child => child.symbol === row.symbol && row.action === (child.action ?? plan.action))
  const { baskets } = batch
  const infer = !batch.linked.size && !batch.scoped
  const inWindow = (row: OrderEvidence) => {
    const created = Date.parse(row.created_at ?? '')
    return created >= record.createdAt && created <= record.createdAt + ORDER_REQUEST_TIMEOUT_MS
  }
  if (infer) {
    if (!plan.etfId || pending.some(other => other !== record && other.kind === 'etf' &&
      other.accountId === record.accountId && other.etf?.etfId === plan.etfId &&
      (!other.etf?.action || other.etf.action === plan.action))) return
    for (const row of [...orders, ...comps]) {
      if (!row.etf_basket_id || etfOwner(row) !== plan.etfId || !sameAction(row) || !inWindow(row)) continue
      if (row.intent_id || (row.idempotency_key && !compensationIdFromKey(row.idempotency_key))) return
      baskets.add(row.etf_basket_id)
    }
  }
  if (baskets.size > 1 || (infer && !baskets.size)) return
  if (infer) {
    const [basketId] = baskets
    batch = etfBatch({ ...record, etf: { ...plan, basketId } }, orders, comps)
  } else plan = executionPlan(plan, batch)
  const { comps: batchComps, orders: batchOrders } = batch
  const matches = new Map<string, OrderEvidence>()
  const dispatched = new Set<string>()
  const statuses = new Set<string>()
  for (const row of [...batchOrders, ...batchComps]) {
    const kind = row.source || row.leg_type
    const key = row.idempotency_key
    if ((kind && kind !== 'custom_etf') || (etfOwner(row) && etfOwner(row) !== plan.etfId) ||
      (plan.action && row.etf_trade_action && plan.action !== row.etf_trade_action) ||
      (row.etf_basket_id && baskets.size && !baskets.has(row.etf_basket_id)) ||
      row.has_pending_resume || row.has_cancellable_remainder ||
      (row.intent_id && !matchesEtfIntent(record, row.intent_id)) ||
      (key?.startsWith('etftrade-') && !matchesSubmission(key, record.key))) return
    if (infer && (etfOwner(row) !== plan.etfId || !sameAction(row) || !inWindow(row) ||
      (key && !compensationIdFromKey(key)))) return
    const compId = compensationIdFromKey(key)
    if (compId && row.comp_id && compId !== dispatchCompensationId(row)) return
  }
  for (const order of batchOrders) {
    const id = order.idempotency_key || order.id || order.comp_id
    if (!id || !Object.hasOwn(confirmedOrderLabels, order.status) || order.status === 'cancel_pending') return
    const compId = dispatchCompensationId(order)
    if (compId) dispatched.add(compId)
    matches.set(id, order)
    statuses.add(order.status)
  }
  const seen = new Set<string>()
  for (const comp of batchComps) {
    const id = comp.id || comp.comp_id || comp.idempotency_key || comp.intent_id
    if (!id || seen.has(id) || unclearCompensation(comp)) return
    seen.add(id)
    // A dispatched compensation and its order are the same evidence. A
    // pre-open reservation, however, can cover both TW lots before dispatch.
    if (dispatched.has(id) || (comp.idempotency_key && matches.has(comp.idempotency_key))) {
      if (activeCompStatuses.has(comp.status)) return
      continue
    }
    const lots = plan.children.filter(child => child.symbol === comp.symbol && child.action === comp.action)
    if (comp.planned_exec_qty != null && (!comp.quantity || comp.planned_exec_qty > comp.quantity)) return
    const reservation = !infer && comp.planned_exec_qty != null ? { ...comp, quantity: comp.planned_exec_qty } : comp
    const whole = lots.length > 1 && reservation.quantity === lots.reduce((n, child) => n + (child.quantity ?? 0), 0)
    if (activeCompStatuses.has(comp.status)) {
      // A reservation may prove a missing leg, but cannot also settle an
      // already covered leg. Wait for the queue and order feeds to agree.
      const covered = [...matches.values()].filter(o => o.symbol === comp.symbol &&
        (!comp.action || !o.action || o.action === comp.action))
      if (covered.length && (whole || covered.length >= lots.length)) return
    }
    for (let i = 0; i < (whole ? lots.length : 1); i++) matches.set(`queue:${id}|${i}`, reservation)
    statuses.add(comp.status)
  }
  if (!coversEtfBasket(plan, matches) || !samePlannedShares(plan, matches, infer)) return
  if ((live.open_orders_count ?? 0) > orders.filter(o => (batchOrders.includes(o) || etfOwner(o) === plan.etfId) &&
    (o.status === 'submitted' || o.status === 'partially_filled' || unclearOrder(o))).length) return
  return [...statuses]
}

export function reconcilePendingUnknownOrders(
  accountId: string,
  orders: OrderEvidence[],
  etfs: readonly (EtfState | Partial<CustomETFTradeResult>)[] = [],
  compensations: readonly CompensationEvidence[] | null = []
): ReconciledUnknownAlert[] {
  if (!accountId || !Array.isArray(orders) || (!orders.length && !etfs.length && !compensations?.length)) return []
  const now = Date.now()
  const rows = _readPendingOrders()
  const resolved: ReconciledUnknownAlert[] = []
  let updated = false
  const next = rows.filter((r) => {
    if (!r.unknownAlert || r.accountId !== accountId || !r.key) return true
    // A failed queue read must not turn a transient rejection into a final
    // result. Keep this ticket for the next healthy refresh.
    if (r.kind === 'manual_bot' && !compensations) return true
    let batch: EtfBatch | undefined
    if (r.kind === 'etf') {
      if (!r.etf || !compensations) return true
      const live = etfs.find((s): s is EtfState => 'id' in s && s.id === r.etf?.etfId)
      const parent = etfs.find((s): s is Partial<CustomETFTradeResult> => !('id' in s) && Boolean(matchesParent(r, s)))
      const recovering = !parent && Boolean(r.etf.unverifiedPlan) && !r.etf.mixedCancellation && !r.etf.resumable &&
        !r.etf.retirementPending && r.etf.children.every(child => !child.key && !child.compId && !child.compKey)
      batch = etfBatch(r, orders, compensations, parent)
      const hasSnapshot = typeof live?.has_unclear_orders === 'boolean' &&
        (batch.scoped || typeof live.has_pending_resume === 'boolean')
      const busy = etfHasPendingWork(r, live, batch, orders, compensations, recovering)
      if (recovering) {
        if (busy || !hasSnapshot || now - r.createdAt < 15_000) return true
        const confirmedStatuses = recoveredBasketStatuses(r, r.etf, live, orders, compensations, rows, batch)
        if (!confirmedStatuses) return true
        resolved.push({ record: r, confirmedStatuses })
        return false
      }
      if (parent) {
        const state = etfExecutionState(parent, priorEtfCount(r.etf, parent.planned_count))
        if (state.cancelled) {
          if (busy) return true
          resolved.push({ record: r, confirmedStatuses: ['cancelled'] })
          return false
        }
        if (parent.planned_count || state.requiresReconciliation || state.queued) {
          r.etf = reportedBasket(r.etf, parent, state.resumable)
          updated = true
        }
        if (busy || state.requiresReconciliation || state.queued) return true
        if (parent.planned_count === state.planned && state.legs.length === state.planned && state.planned > 0) {
          const statuses = [...new Set(state.legs.map(leg => leg.status))]
          resolved.push({ record: r, confirmedStatuses: statuses })
          return false
        }
      }
      if (busy) return true
      // An empty feed alone cannot acknowledge a cancellation request.
      if (r.etf.retirementPending && hasSnapshot && !r.etf.unverifiedPlan && !r.etf.mixedCancellation &&
          (!live.has_pending_resume || batch.orders.length || batch.comps.length)) {
        resolved.push({ record: r, confirmedStatuses: ['cancelled'] })
        return false
      }
      // Orders alone cannot tell whether the server still intends to send a
      // repriced HOLD or a queued seller after the parent was cancelled.
      if ((r.etf.unverifiedPlan || r.etf.mixedCancellation) && !hasSnapshot) return true
    }
    if (!orders.length && r.kind !== 'manual_bot') return true
    // The grace period lets the feed settle. Elapsed time alone cannot prove basket completion.
    if (now - Number(r.createdAt || 0) < 15_000) return true
    const confirmedStatuses = confirmedOrderStatuses(r, orders, compensations ?? [], batch)
    if (!confirmedStatuses) return true
    resolved.push({ record: r, confirmedStatuses })
    return false
  })
  if (updated || resolved.length > 0) {
    _writePendingOrders(next)
  }
  return resolved
}

export const reconcileUnknownOrderAlertsWithOrders = reconcilePendingUnknownOrders

export function formatReconciledAlertSummary(items: ReconciledUnknownAlert[]): string {
  return items
    .map((x) => {
      if (x.record.kind === 'etf' && x.confirmedStatuses.length === 1 && x.confirmedStatuses[0] === 'cancelled') {
        return `${x.record.summary}（已確認停止續送，請至歷史委託核對已送出的部分）`
      }
      const lbl = x.confirmedStatuses.map((s) => confirmedOrderLabels[s] || compensationLabels[s] || '委託狀態已更新').join('/')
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
    } & Partial<SpotSplitExpectation>,
    accountId?: BrokerType,
    idempotencyKey?: string
  ) =>
    request<SpotOrderResult>(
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
  cancelCustomETFCompensations: async (etfId: string, accountId?: BrokerType, hasPendingResume = false) => {
    const account = accountId || _tabAccountId
    const resumeKey = pendingEtfResumeKey(account, etfId)
    const cancel = (route: string) => request<EtfCancelResult>(
      `/api/custom-etfs/${encodeURIComponent(etfId)}/${route}`, { method: 'POST' }, accountId)
    // Only try the alternate route on a definite routing failure. A timeout
    // may already have cancelled the original queue.
    const result = await cancel('compensations/cancel').catch((error: ApiRequestError) => {
      if (error.status !== 404 && error.status !== 405) throw error
      return cancel('cancel-comps')
    })
    const outcome = etfCancelOutcome(result, etfId)
    if (resumeKey && outcome.checkRetirement && result.etf_id === etfId &&
      (hasPendingResume || result.resume_cancelled === true)) trackEtfRetirement(account, resumeKey)
    return { ...result, outcome }
  },
  flushCompensation: (simulateOpen = false, accountId?: BrokerType) =>
    request<{ processed: number; results: unknown[] }>(
      `/api/compensation/flush?simulate_open=${simulateOpen ? 'true' : 'false'}`,
      { method: 'POST' },
      accountId
    ),
  getOrders: (accountId?: BrokerType) =>
    request<OrderRecord[]>('/api/orders', undefined, accountId),
  getCompensationOrders: (accountId?: BrokerType) =>
    request<QueuedCompensationOrder[]>('/api/compensation', undefined, accountId),
  cancelOrder: (orderId: string, accountId?: BrokerType) =>
    request<{ ok: boolean; status: string; order?: OrderRecord; message?: string }>(
      `/api/orders/${encodeURIComponent(orderId)}/cancel`,
      { method: 'POST' },
      accountId
    ),
  resolveReviewOrder: (
    orderId: string,
    payload: ReviewRequest,
    accountId?: BrokerType,
    idempotencyKey?: string
  ) => {
    const headers: Record<string, string> = {}
    if (payload.action === 'mark_filled' || idempotencyKey) {
      headers['X-Idempotency-Key'] = idempotencyKey || createIdempotencyKey('res')
    }
    return request<{
      ok: boolean
      order: OrderRecord
      broker_verified_unfilled?: boolean
      broker_verified?: boolean
      warning?: string
    }>(
      `/api/orders/${encodeURIComponent(orderId)}/resolve-review`,
      {
        method: 'POST',
        headers,
        body: JSON.stringify(payload),
      },
      accountId
    )
  },
  reverseManualFill: async (orderId: string, payload: ReversalRequest, accountId: BrokerType, idempotencyKey: string) => {
    const revision = requireReversalRevision(orderId, payload.expected_revision)
    return request<{ ok: boolean; order: OrderRecord }>(
      `/api/orders/${encodeURIComponent(orderId)}/reverse-manual-fill`,
      {
        method: 'POST',
        headers: { 'X-Idempotency-Key': idempotencyKey.trim() },
        body: JSON.stringify({ note: payload.note.trim(), expected_revision: revision }),
      },
      accountId
    )
  },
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
      reconciliation?: AccountReconciliation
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
    request<{ synced_events: unknown[]; reconciliation: AccountReconciliation }>(
      '/api/broker/sync',
      { method: 'POST' },
      accountId
    ),
  applyBrokerCashSync: (accountId?: BrokerType, confirmTwT0Settled = false) =>
    request<{
      previous_broker_cash_usd: number
      new_broker_cash_usd: number
      delta_usd: number
      reconciliation: AccountReconciliation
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
