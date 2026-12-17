import type { BotManualOrderResult, ManualOrderLeg, OrderRecord, SpotOrderResult } from '../types'

export interface ApiRequestError extends Error {
  status?: number
  payload?: Record<string, unknown>
  code?: string
  idempotencyState?: string
  idempotentReplay?: boolean
  orderOutcome?: string
  isAmbiguousOrder?: boolean
  definitelyUnsent?: boolean
  writeQueueFull?: boolean
  spotResult?: SpotOrderResult
}

export function isSpotOutcomeUnknown(result: SpotOrderResult) {
  const unresolved = (o: OrderRecord) =>
    o.status === 'unknown' || o.status === 'needs_review' || o.status === 'pending_submit'
  return Boolean(result.unknown || (result.execution_summary?.unknown_shares ?? 0) > 0 ||
    (result.order && unresolved(result.order)) || result.split_orders?.some(unresolved))
}

// Both a successful response and an HTTP error can contain a first-leg ACK
// alongside an unresolved later leg. Scan every representation before treating
// any "unsent" or partial-failure message as conclusive.
export function manualOrderIssue(result: BotManualOrderResult) {
  const legs: ManualOrderLeg[] = [result]
  for (const rows of [result.legs, result.split_orders, result.split_results]) {
    if (Array.isArray(rows)) legs.push(...rows)
  }
  let unknown = (result.unknown_count ?? 0) > 0
  for (const leg of legs) {
    if (!leg) continue
    if (Array.isArray(leg.orders)) legs.push(...leg.orders)
    const statuses = [leg.status, leg.order?.status]
    if (leg.event === 'order_needs_review' || statuses.includes('needs_review')) return 'needs_review'
    if (leg.unknown || leg.event === 'order_unknown' || statuses.includes('unknown') ||
        statuses.includes('pending_submit')) unknown = true
  }
  return unknown ? 'unknown' : undefined
}

export function isProcessingConflict(err: unknown): boolean {
  const e = err as (ApiRequestError & { idempotency_state?: unknown }) | undefined
  if (e?.status !== 409) return false
  // A cross-origin response can expose only the original write guard detail.
  const processing = (state: unknown) => typeof state === 'string' && /^(processing|in[_ -]progress)$/i.test(state.trim())
  return processing(e.idempotencyState) || processing(e.idempotency_state) ||
    /^(?:相同操作|相同請求)(?:[（(][^）)]*[）)])?仍在處理中|^processing$|^in[_ -]progress$/i.test(e.message?.trim() ?? '')
}

export function isDefinitelyUnsent(error?: Partial<ApiRequestError>): boolean {
  return error?.definitelyUnsent === true || error?.spotResult?.definitely_unsent === true
}

export function isAmbiguousOrderError(err: unknown): boolean {
  const e = err as ApiRequestError | undefined
  if (!e) return false
  if (e.isAmbiguousOrder || e.orderOutcome === 'unknown' || isProcessingConflict(e) ||
      (e.spotResult && isSpotOutcomeUnknown(e.spotResult))) return true
  // A pre-dispatch block can be a 503 and mention a broker timeout.
  if (isDefinitelyUnsent(e)) return false
  if (typeof e.status === 'number' && e.status >= 500) return true
  return e.name === 'AbortError' || /不明|待對帳|逾時|連線中斷|NETWORK_UNREACHABLE|timeout/i.test(e.message || '')
}

export function isDefiniteRejectionError(err: unknown): boolean {
  const e = err as ApiRequestError | undefined
  return (isDefinitelyUnsent(e) || e?.status === 400 || e?.status === 422) &&
    !isAmbiguousOrderError(e)
}

// A completed conflict has this meaning only for a local review or reversal.
export function isReviewConflict(err: unknown): boolean {
  const e = err as ApiRequestError | undefined
  return e?.status === 409 && !isProcessingConflict(e) && !e.isAmbiguousOrder && e.orderOutcome !== 'unknown'
}
