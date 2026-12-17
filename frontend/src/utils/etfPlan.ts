import type { EtfOrderExpectation } from '../api.ts'
import type { BotManualOrderResult, CustomETFItem, CustomETFTradePreview, CustomETFTradeResult } from '../types'
import { etfExecutionState, isDeferredEtfLeg, isPermanentEtfSkip, isQueuedEtfLeg } from './etfReceipt.ts'

export type EtfTicket = Pick<CustomETFItem, 'id' | 'ticker' | 'has_pending_resume'> & { constituents?: readonly { symbol: string }[] }
export type BasketPreview = Pick<CustomETFTradePreview, 'legs' | 'executable_legs_count' | 'has_pending_resume'> &
  Partial<Pick<CustomETFTradePreview, 'action' | 'has_untradable' | 'has_untradable_quotes'>>

export function plannedBasket(etf: EtfTicket, preview?: BasketPreview, action = preview?.action): EtfOrderExpectation {
  // A missing preview is different from an explicit decision to hold. A
  // subsequent server receipt still supersedes this tentative list.
  const children: EtfOrderExpectation['children'] = []
  const holdSymbols: string[] = []
  if (preview) {
    for (const leg of preview.legs) {
      if (leg.action === 'HOLD') holdSymbols.push(leg.symbol)
      if ((leg.action !== 'BUY' && leg.action !== 'SELL') || !(leg.planned_shares > 0)) continue
      const lots = leg.tw_legs?.filter(lot => lot.quantity > 0)
      // Preserve the full quantity when the lot breakdown is incomplete.
      const split = lots?.reduce((sum, lot) => sum + lot.quantity, 0) === leg.planned_shares
      for (const quantity of split && lots ? lots.map(lot => lot.quantity) : [leg.planned_shares]) {
        children.push({ symbol: leg.symbol, action: leg.action, quantity })
      }
    }
  } else {
    for (const { symbol } of etf.constituents ?? []) children.push({ symbol })
  }
  return { etfId: etf.id, action, unverifiedPlan: true, plannedCount: children.length,
    expectedMinChildren: children.length, children, ...(holdSymbols.length && { holdSymbols }) }
}

function hasPlanCount(count?: number) {
  return Number.isSafeInteger(count) && (count ?? 0) > 0
}

// Strip only a terminal lot index. Gap refills use |0, TW splits use |twleg|1.
export function compensationIdFromKey(key?: string | null) {
  if (typeof key === 'string') return key.match(/^comp:(.+?)(?:\|(?:twleg\|)?\d+)?$/)?.[1]
}

export function dispatchCompensationId(order: { comp_id?: string | null; idempotency_key?: string | null }) {
  return compensationIdFromKey(order.comp_id) || order.comp_id || compensationIdFromKey(order.idempotency_key)
}

// The server may resize a TW round/odd split. Only a previously confirmed
// server plan supplies a lower bound on a partial replay.
export function priorEtfCount(plan: EtfOrderExpectation, count?: number) {
  return plan.unverifiedPlan && hasPlanCount(count) ? 0 : plan.plannedCount
}

export function reportedBasket(plan: EtfOrderExpectation, result: Partial<CustomETFTradeResult> | BotManualOrderResult, resumable = false): EtfOrderExpectation {
  const original = !plan.plannedCount && 'etf' in result && result.etf?.constituents?.length ? plannedBasket(result.etf) : plan
  const prior = priorEtfCount(original, result.planned_count)
  const { legs, basketId, intentId, queued, parentCancelled, unknownCount } = etfExecutionState(result, prior)
  const remaining = [...original.children]
  const children: EtfOrderExpectation['children'] = []
  let skipped = 0
  for (const leg of legs) {
    const symbol = leg.symbol || leg.order?.symbol
    const queuedLeg = isQueuedEtfLeg(leg)
    const key = leg.order?.idempotency_key || (!queuedLeg ? leg.idempotency_key : undefined)
    const compKey = leg.compensation_idempotency_key || (queuedLeg ? leg.idempotency_key : undefined)
    const compId = leg.compensation_id || (leg.order && dispatchCompensationId(leg.order)) || compensationIdFromKey(compKey || key)
    const action = leg.order?.action ?? leg.action ?? (original.action === 'REBALANCE' ? undefined : original.action)
    const index = remaining.findIndex(child => {
      if (key && child.key) return child.key === key
      if (compId && child.compId) return child.compId === compId
      if (compKey && child.compKey) return child.compKey === compKey
      return symbol && child.symbol === symbol && (!action || !child.action || child.action === action)
    })
    const matched = index < 0 ? undefined : remaining.splice(index, 1)[0]
    if (isPermanentEtfSkip(leg) || (!leg.order && (leg.status === 'cancelled' ||
      (parentCancelled && isDeferredEtfLeg(leg))))) skipped++
    else if (parentCancelled || !queuedLeg) {
      // A queued replacement can dispatch under a new key. A known broker
      // order, including each split lot, still needs its exact identity.
      // A receipt records the actual sized order. Filled shares alone never
      // shrink an outstanding order or replace an omitted sibling.
      const child = { ...matched, symbol: symbol || matched?.symbol, action: action ?? matched?.action,
        quantity: leg.order?.quantity ?? leg.quantity ?? matched?.quantity,
        key: key || (queuedLeg && (compId || compKey) ? undefined : matched?.key) }
      if (compId) child.compId = compId
      if (compKey) child.compKey = compKey
      children.push(child)
    }
  }
  // Always subtract exclusions from the full plan. Replaying the same partial receipt
  // must not exclude the same queued or skipped leg a second time.
  const visibleSkips = legs.filter(leg => leg.status.startsWith('skipped') || isPermanentEtfSkip(leg)).length
  const missingSkips = parentCancelled ? 0 : Math.max(0, (result.skipped_count ?? 0) - visibleSkips)
  const plannedCount = Math.max(prior, result.planned_count ?? 0, legs.length + missingSkips)
  // skipped_count also includes deferred legs, even when the replay omits their rows.
  const excluded = skipped + (parentCancelled ? 0 : queued)
  const expectedMinChildren = Math.max(children.length, plannedCount - excluded, unknownCount)
  // Keep omitted legs when identifiable. With only aggregate counts we cannot guess which symbol was skipped.
  const missing = expectedMinChildren - children.length
  if (remaining.length <= missing) children.push(...remaining)
  else if (missing && original.unverifiedPlan && remaining.every(child => child.symbol === remaining[0].symbol)) {
    // A count-only reply can collapse a split without losing its one symbol.
    children.push(...remaining.slice(0, missing).map(({ symbol }) => ({ symbol })))
  }
  return {
    ...original, unverifiedPlan: Boolean(original.unverifiedPlan && !hasPlanCount(result.planned_count)),
    basketId: basketId ?? original.basketId, intentId: intentId ?? original.intentId,
    resumable: parentCancelled ? false : resumable || original.resumable,
    mixedCancellation: parentCancelled || original.mixedCancellation, plannedCount, expectedMinChildren, children,
  }
}
