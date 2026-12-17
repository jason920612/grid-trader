import type { CurrencyType, OrderRecord, ReviewRevision } from '../types'
import { reviewErrorNotice } from './orderNotice.ts'
import { isDefiniteRejectionError, isReviewConflict } from './requestErrors.ts'

export interface ReviewPayload {
  action: 'mark_cancelled' | 'mark_filled'
  fill_price?: number
  filled_quantity?: number
  fee_usd?: number
  broker_order_id?: string
  fee_only?: boolean
  note?: string
}

export type ReviewRequest = ReviewPayload & { expected_revision?: OrderRecord['review_revision'] }
export type ReversalRequest = { note: string; expected_revision: ReviewRevision }
type ReviewInstruction = Omit<ReviewPayload, 'action'> & {
  action: ReviewPayload['action'] | 'reverse_manual_fill'
}
type ReviewOrder = Pick<OrderRecord, 'id' | 'updated_at' | 'created_at' | 'review_revision'>
type ReviewKeys = Map<string, string>

export function requireReversalRevision(orderId: string, revision?: ReviewRevision) {
  if (!revision || revision.order_id !== orderId) {
    throw new Error('本機帳務核對缺少有效的委託版本，未執行沖銷。請重新整理並核對最新委託與帳款。')
  }
  return revision
}

export function blankReviewFeeText(
  order: Pick<OrderRecord, 'fee_manually_verified' | 'booked_fee_usd'>,
  currency: CurrencyType
) {
  return order.fee_manually_verified
    ? `將保留先前已核對並入帳的手續費 ${currency} ${order.booked_fee_usd}`
    : '將依新的成交均價重新計算手續費'
}

export async function reportReviewError(
  action: string,
  error: unknown,
  order: Pick<OrderRecord, 'id' | 'symbol'>,
  notify: (message: string) => void,
  refresh: () => Promise<void>
) {
  notify(reviewErrorNotice(action, error, order))
  // Even a declined correction can coincide with a broker fill. Only refresh reads.
  await refresh().catch(() => {})
}

function orderScope(account: string, order: ReviewOrder) {
  return JSON.stringify([account, order.id]) + ':'
}

function revisionScope(account: string, order: ReviewOrder) {
  // A reversal can share the original timestamp. JSON member order is immaterial.
  return orderScope(account, order) + JSON.stringify([
    order.updated_at || order.created_at || '',
    order.review_revision ? Object.entries(order.review_revision).sort() : null,
  ]) + ':'
}

// The App-owned key map also holds the exact form values. Only offer them again
// for the same account, order, server revision and kind of correction.
export function pendingFillReview(keys: ReviewKeys, account: string, order: ReviewOrder, feeOnly: boolean) {
  const scope = revisionScope(account, order)
  for (const signature of keys.keys()) {
    if (!signature.startsWith(scope)) continue
    const input = JSON.parse(signature.slice(scope.length)) as ReviewInstruction
    if (input.action === 'mark_filled' && input.fee_only === feeOnly) return input
  }
}

export function clearReviewIdempotencyKey(keys: ReviewKeys, account: string, order: ReviewOrder, expectedKey?: string) {
  const scope = orderScope(account, order)
  for (const [signature, key] of keys) {
    if (signature.startsWith(scope) && (!expectedKey || key === expectedKey)) keys.delete(signature)
  }
}

export function resolveIdempotencyKey(
  keys: ReviewKeys,
  account: string,
  order: ReviewOrder,
  input: ReviewInstruction,
  makeKey: (prefix: string) => string
) {
  // The form sends numbers. Use their JSON representation, preserving omitted fields vs explicit zero.
  const signature = revisionScope(account, order) + JSON.stringify({
    action: input.action,
    fill_price: input.fill_price,
    filled_quantity: input.filled_quantity,
    fee_usd: input.fee_usd,
    broker_order_id: input.broker_order_id?.trim() || '',
    fee_only: input.fee_only ?? false,
    note: input.note ?? '',
  })
  const pending = keys.get(signature)
  if (pending) return pending

  // One outstanding instruction per order. Changing it invalidates even a later edit back to the old values.
  clearReviewIdempotencyKey(keys, account, order)
  const key = makeKey(input.action === 'reverse_manual_fill' ? 'rev' : 'res')
  keys.set(signature, key)
  return key
}

async function withReviewAttempt<T extends { ok: boolean }>(
  keys: ReviewKeys,
  account: string,
  order: ReviewOrder,
  input: ReviewInstruction,
  makeKey: (prefix: string) => string,
  send: (key: string) => Promise<T>
): Promise<T> {
  // An earlier response must never retire the key of a newer instruction.
  const key = resolveIdempotencyKey(keys, account, order, input, makeKey)
  try {
    const result = await send(key)
    if (result.ok) clearReviewIdempotencyKey(keys, account, order, key)
    return result
  } catch (err) {
    if (isReviewConflict(err) || isDefiniteRejectionError(err)) {
      clearReviewIdempotencyKey(keys, account, order, key)
    }
    throw err
  }
}

export function withReviewIdempotency<T extends { ok: boolean }>(
  keys: ReviewKeys,
  account: string,
  order: ReviewOrder,
  input: ReviewPayload,
  makeKey: (prefix: string) => string,
  send: (key: string, request: ReviewRequest) => Promise<T>
) {
  return withReviewAttempt(keys, account, order, input, makeKey,
    key => send(key, { ...input, expected_revision: order.review_revision }))
}

export async function confirmManualReversal<T extends { ok: boolean }>(
  keys: ReviewKeys,
  account: string,
  order: ReviewOrder,
  makeKey: (prefix: string) => string,
  confirm: () => Promise<boolean>,
  send: (key: string, request: ReversalRequest) => Promise<T>
) {
  // Copy the flat server revision before the dialog opens, including the snapshot digest.
  const revision = requireReversalRevision(order.id, order.review_revision)
  const target = { ...order, review_revision: { ...revision } }
  if (!await confirm()) return null
  const note = '人工輸入更正沖銷'
  return withReviewAttempt(keys, account, target, { action: 'reverse_manual_fill', note }, makeKey,
    key => send(key, { note, expected_revision: target.review_revision }))
}
