import {
  clearPendingOrderKey, getOrCreatePendingOrderKey, getUnresolvedUnknownOrders,
  markPendingOrderUnknown, type OrderExpectation, type OrderExpectationUpdate, type PendingOrderRecord,
} from '../api.ts'
import { isAmbiguousOrderError, isDefiniteRejectionError, isDefinitelyUnsent, type ApiRequestError } from './requestErrors.ts'
import { isRetiredEtfBasket } from './etfReceipt.ts'

export function hasUnresolvedUnknownKey(key: string): boolean {
  return getUnresolvedUnknownOrders().some(row => row.key === key)
}

// A validation error can precede the idempotency lookup. Only a refusal of
// the original order settles an earlier unknown, even for HTTP 400/422.
function isReplayRejection(error: Partial<ApiRequestError>, key: string): boolean {
  const order = error.spotResult?.order
  return error.idempotencyState === 'rejected' ||
    (error.idempotentReplay === true && error.orderOutcome === 'rejected') ||
    (order?.idempotency_key === key && order.status === 'rejected') ||
    error.message?.startsWith('先前同識別碼委託已遭券商拒單') === true
}

export function beginOrderSubmission(
  kind: PendingOrderRecord['kind'], accountId: string, sig: string, prefix: string, summary: string,
  expectation: OrderExpectation = {}
) {
  const key = getOrCreatePendingOrderKey(kind, accountId, sig, prefix, summary, expectation)
  const hasUnknown = () => hasUnresolvedUnknownKey(key)
  const clear = () => clearPendingOrderKey(kind, accountId, sig, key)
  const markUnknown = (reason: string, update?: OrderExpectationUpdate) =>
    markPendingOrderUnknown(kind, accountId, sig, summary, reason, key, expectation, update)

  // A response for another request must never change this ticket's plan.
  function outcomePayload(error: unknown) {
    const payload = (error as ApiRequestError)?.payload
    if (!payload || (payload.idempotency_key != null && payload.idempotency_key !== key)) return
    if (isAmbiguousOrderError(error) || (kind === 'etf' && payload.idempotent_replay === true &&
      isRetiredEtfBasket(payload))) return payload
  }

  // Leave the original alert intact, including its reconciliation time and
  // any spot shares still to verify. A blocked retry is not a new unknown.
  function retryWarning(error: Partial<ApiRequestError>, previous: string, spotDetails?: string) {
    if (!hasUnknown()) return
    if (isDefinitelyUnsent(error)) {
      const retry = spotDetails ? `本次重試回報\n${spotDetails}\n`
        : error.writeQueueFull ? '寫入佇列忙碌，本次重試確定未送出。' : '本次重試確定未送出。'
      return `${retry}前次${previous}`
    }
    if (!isReplayRejection(error, key)) return `本次重試未能確認原結果。前次${previous}`
  }

  function fail(
    error: unknown, unknownMessage: string,
    previous = `${summary}結果仍不明，系統會自動核對，切勿重複送單。`
  ) {
    if (!isDefiniteRejectionError(error)) {
      markUnknown(unknownMessage)
      return { rejected: false, message: unknownMessage }
    }
    const warning = retryWarning(error as ApiRequestError, previous)
    if (warning) return { rejected: false, message: warning }
    clear()
    return { rejected: true, message: (error as Error).message }
  }

  return { key, hasUnknown, clear, markUnknown, outcomePayload, retryWarning, fail }
}
