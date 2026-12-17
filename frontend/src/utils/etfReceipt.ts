import type { BrokerType, CustomETFTradeLegResult, CustomETFTradeResult } from '../types'
import { orderCheckPlace } from './marketCopy.ts'
import { orderNotice } from './orderNotice.ts'

const shares = (value: number) => `${value.toLocaleString('zh-TW')} 股`
const workingText = (value?: number) => value == null ? '掛單股數待核對' : `掛單中 ${shares(value)}`
const workingStatuses = new Set(['submitted', 'partially_filled', 'cancel_pending'])
// A replay synthesizes skipped_<aborted_reason> for missing children. Only
// explicit final exclusions can reduce the basket. In particular, cash,
// connectivity and unknown-order skips may still be sent by etf_resume.
const permanentSkips = new Set([
  'skipped_zero_shares', 'skipped_zero_share', 'skipped_already_at_target', 'skipped_at_target',
  'skipped_insufficient_shares', 'skipped_blocked', 'skipped_limit', 'skipped_kill_switch',
  'skipped_cancelled', 'skipped_aborted',
])
type LegStatus = Pick<CustomETFTradeLegResult, 'status' | 'quantity'> & Partial<CustomETFTradeLegResult>
export function isPermanentEtfSkip(leg: LegStatus) {
  return permanentSkips.has(leg.status) || (leg.status === 'skipped' && leg.quantity === 0) ||
    (!leg.order && ['failed', 'cancelled_user', 'cancelled_gap_chase', 'expired_unfilled'].includes(leg.status))
}

export function isDeferredEtfLeg(leg: LegStatus) {
  return leg.status === 'deferred' || (leg.status.startsWith('skipped') && !isPermanentEtfSkip(leg))
}

const finalAbortReasons = new Set(['kill_switch', 'cancelled', 'aborted', 'failed'])
const queuedStatuses = new Set(['queued', 'processing', 'resting_limit'])
const unclearStatuses = new Set(['unknown', 'pending_submit', 'needs_review'])
const confirmedLegs = new Set([...workingStatuses, ...queuedStatuses, 'filled', 'partially_filled_cancelled',
  'cancelled', 'rejected', 'expired'])

export function isQueuedEtfLeg(leg: LegStatus) {
  return queuedStatuses.has(leg.status) || queuedStatuses.has(leg.compensation_status ?? '')
}

type Execution = Omit<Partial<CustomETFTradeResult>, 'legs'> & { legs?: LegStatus[] }

// A replay can carry the batch identity only on its persisted children.
export function receiptBatch(result: Execution) {
  const orders = Array.isArray(result.legs) ? result.legs.map(leg => leg?.order) : []
  const rows = [...orders, ...(Array.isArray(result.compensations) ? result.compensations : [])]
  const baskets = new Set(rows.flatMap(row => row?.etf_basket_id ? [row.etf_basket_id] : []))
  const intents = new Set(rows.flatMap(row => row?.intent_id ? [row.intent_id.replace(/\|leg:\d+$/, '')] : []))
  return {
    basketId: result.etf_basket_id || (baskets.size === 1 ? [...baskets][0] : undefined),
    intentId: result.intent_id || (intents.size === 1 ? [...intents][0] : undefined),
  }
}

function normalizeStatus(status?: string | null) {
  return typeof status === 'string' ? status.toLowerCase() : ''
}

// A compensation can be present in both lists or only in the live queue.
// Preserve distinct split orders even when they share a compensation ID.
function etfExecutionLegs(result: Execution) {
  const legs: LegStatus[] = (Array.isArray(result.legs) ? result.legs : []).map(leg => {
    const status = normalizeStatus(leg?.status) || 'unknown'
    const order = normalizeStatus(leg?.order?.status)
    const comp = normalizeStatus(leg?.compensation_status)
    const unclear = [order, status, comp].find(s => unclearStatuses.has(s))
    const working = comp === 'executed' && workingStatuses.has(order) ? order : ''
    const queued = !working && [status, comp].find(s => queuedStatuses.has(s))
    return { ...leg, status: unclear || working || queued || status, compensation_status: queued || comp }
  })
  for (const comp of Array.isArray(result.compensations) ? result.compensations : []) {
    const status = normalizeStatus(comp?.status)
    const order = comp?.order
    const orderStatus = normalizeStatus(order?.status)
    const unclear = [orderStatus, status].find(s => unclearStatuses.has(s)) ||
      (comp?.wait_code === 'unknown_reconcile' ? 'unknown' : '')
    // "executed" completes dispatch, not the embedded broker order.
    const working = status === 'executed' && workingStatuses.has(orderStatus)
    if (!unclear && !working && !queuedStatuses.has(status)) continue
    const symbol = order?.symbol || comp.symbol
    const action = order?.action || comp.action
    const compId = comp.id || order?.comp_id
    const match = legs.find(leg => {
      if (order?.idempotency_key && leg.order?.idempotency_key) return order.idempotency_key === leg.order.idempotency_key
      if (order?.id && leg.order?.id) return order.id === leg.order.id
      const id = leg.compensation_id || leg.order?.comp_id
      if (id && compId) return id === compId
      return symbol && leg.symbol === symbol && (!leg.action || !action || leg.action === action)
    })
    const effective = unclear || (working ? orderStatus : status)
    if (match) {
      match.compensation_id ??= compId
      match.compensation_idempotency_key ??= comp.idempotency_key
      if (working && order && !workingStatuses.has(match.status)) {
        // A saved queue leg may still contain zero working shares from before dispatch.
        match.order = order
        match.quantity = order.quantity ?? match.quantity
        match.filled_shares = order.filled_quantity
        match.working_shares = undefined
      } else match.order ??= order
      match.compensation_status = status
      if (!unclearStatuses.has(match.status)) match.status = effective
    } else {
      legs.push({ symbol, action, quantity: order?.quantity ?? comp.quantity, status: effective,
        compensation_id: compId, compensation_idempotency_key: comp.idempotency_key, compensation_status: status, order })
    }
  }
  return legs
}

export function etfExecutionState(result: Execution, priorPlanned = 0) {
  const legs = etfExecutionLegs(result)
  const planned = Math.max(priorPlanned, result.planned_count ?? 0, legs.length)
  const aborted = finalAbortReasons.has(result.aborted_reason ?? '')
  const { basketId, intentId } = receiptBatch(result)
  const scoped = Boolean(basketId || intentId || result.idempotency_key)
  const resumePending = result.has_pending_resume === true || (!scoped && result.etf?.has_pending_resume === true)
  const remainder = result.has_cancellable_remainder === true || (!scoped && result.etf?.has_cancellable_remainder === true)
  const unclear = result.has_unclear_orders === true || result.etf?.has_unclear_orders === true ||
    (result.etf?.needs_review_count ?? 0) > 0
  const otherUnresolved = legs.some(leg => !confirmedLegs.has(leg.status) && !isPermanentEtfSkip(leg) &&
    !isDeferredEtfLeg(leg))
  // A cancelled broker order on its own says nothing about its siblings.
  const parentCancelled = result.cancelled === true || result.resumable === false ||
    result.event === 'custom_etf_cancelled' || result.aborted_reason === 'cancelled' ||
    (legs.length >= planned && legs.some(leg => leg.status === 'cancelled' && !leg.order) &&
      !legs.some(isDeferredEtfLeg) && !otherUnresolved)
  // A complete cancelled replay can still carry cached aggregate counts.
  // For a sparse reply these totals may be the only evidence of another leg.
  const completeCancel = parentCancelled && legs.length > 0 && legs.length === planned
  const queued = Math.max(legs.filter(isQueuedEtfLeg).length, completeCancel ? 0 : result.queued_count ?? Number(Boolean(result.queued)))
  const unknownCount = Math.max(legs.filter(leg => unclearStatuses.has(leg.status)).length,
    completeCancel ? 0 : result.unknown_count ?? 0)
  const resumable = resumePending || (!parentCancelled && !aborted && (result.resumable === true ||
    result.aborted_reason === 'resume_pending' || legs.some(isDeferredEtfLeg) || Boolean(result.message?.includes('自動續送'))))
  const unresolved = unclear || otherUnresolved || unknownCount > 0 || resumable || remainder ||
    (!completeCancel && result.unknown === true)
  const workingComp = legs.some(leg => leg.compensation_status === 'executed' && workingStatuses.has(leg.status))
  const requiresReconciliation = unresolved || (parentCancelled && (queued > 0 || workingComp))
  const cancelled = parentCancelled && !requiresReconciliation
  return { legs, basketId, intentId, planned, queued, unknownCount, aborted, resumable, parentCancelled, cancelled, unresolved,
    requiresReconciliation }
}

export function isRetiredEtfBasket(result: Partial<CustomETFTradeResult>, priorPlanned = 0) {
  return etfExecutionState(result, priorPlanned).cancelled
}

export function hasUnresolvedEtfLegs(result: Partial<CustomETFTradeResult>) {
  return etfExecutionState(result).requiresReconciliation
}

const legLabels: Record<string, string> = {
  queued: '已預約開盤',
  processing: '預約處理中',
  resting_limit: '等待限價',
  pending_submit: '送單中',
  needs_review: '待核對',
  unknown: '狀態不明，待核對',
  rejected: '遭拒單',
  cancelled: '已撤銷',
  cancelled_user: '已取消預約',
  cancelled_gap_chase: '已取消預約',
  expired: '已失效',
  expired_unfilled: '已逾期',
  partially_filled_cancelled: '剩餘已撤銷',
  failed: '未完成',
}

function legReceipt(leg: LegStatus) {
  const { status, order } = leg
  const quantity = order?.quantity ?? leg.quantity
  const live = workingStatuses.has(status)
  const partial = status === 'partially_filled'
  let filled = leg.filled_shares ?? order?.filled_quantity
  if (filled == null) {
    if (status === 'filled') filled = quantity
    else if (live && leg.working_shares != null) filled = Math.max(0, quantity - leg.working_shares)
    else if (!partial && status !== 'partially_filled_cancelled') filled = 0
  }
  const working = live ? leg.working_shares ?? (filled == null || quantity == null ? undefined : Math.max(0, quantity - filled)) : 0
  // A legacy partial without a quantity is still open. Never turn missing data into zero.
  const active = live && (working == null || working > 0)
  const label = legLabels[status] ?? (status.startsWith('skipped_') ? '尚未送出' : '狀態待確認')
  const booked = filled == null ? '部分成交，成交股數待核對' : `已成交 ${shares(filled)}`
  const text = live
    ? `${booked}，${workingText(working)}${status === 'cancel_pending' ? '（撤單確認中）' : ''}`
    : status === 'filled' ? booked : filled === 0 ? label : `${booked}，${label}`
  const reason = status === 'rejected' ? orderNotice(leg.message, order ?? undefined, '') ||
    orderNotice(order?.reject_category, undefined, '') ||
    orderNotice(order?.note, order ?? undefined, '券商未提供詳細原因，請至歷史委託核對。') : ''
  return { leg, filled, working, active, partial, text: reason ? `${text}（${reason}）` : text }
}

export function etfReceipt(result: CustomETFTradeResult, account: BrokerType, nextOpen?: string, priorPlanned = 0) {
  const { legs, planned, queued, unknownCount, aborted, resumable: resume, parentCancelled,
    cancelled, unresolved, requiresReconciliation } = etfExecutionState(result, priorPlanned)
  const rows = legs.map(leg => {
    const unsent = !leg.order && (isDeferredEtfLeg(leg) || leg.status === 'cancelled')
    if (parentCancelled && !resume && unsent) return { ...legReceipt({ ...leg, status: 'cancelled' }), text: '已取消，未送出' }
    return legReceipt(leg)
  })
  // Replays include cancel_pending in submitted_count. Count those legs only once.
  const partialWorkingCount = rows.filter(row => row.active && row.partial).length
  const submitted = rows.filter(({ leg }) => leg.status === 'submitted' || leg.status === 'cancel_pending')
  const activeSubmitted = submitted.filter(row => row.active).length
  const missingSubmitted = Math.max(0, (result.submitted_count ?? 0) - submitted.length)
  // Parent totals can predate compensation dispatch. Otherwise keep the
  // server's explicit totals, including zero, ahead of legacy estimates.
  const dispatched = rows.some(row => row.active && row.leg.compensation_status === 'executed')
  const active = activeSubmitted + partialWorkingCount
  const workingCount = Math.max(dispatched ? active : 0, result.working_count ?? (active + missingSubmitted))
  function total(field: 'filled' | 'working', reported?: number) {
    if (reported != null && !dispatched) return reported
    if (rows.length !== planned || rows.some(row => row[field] == null)) return reported || undefined
    return Math.max(reported ?? 0, rows.reduce((sum, row) => sum + (row[field] ?? 0), 0))
  }
  const filled = total('filled', result.filled_shares)
  const working = total('working', result.working_shares)
  const unexplainedSkips = result.skipped_count > legs.filter(isPermanentEtfSkip).length
  const unknown = unresolved || (!parentCancelled && !aborted && (unexplainedSkips || !rows.length || rows.length < planned))
  const warning = Boolean(parentCancelled || unknown || result.aborted_reason || result.skipped_count || result.rejected_count ||
    result.cancelled_count || result.partial_cancelled_count)
  const pending = workingCount > 0 || queued > 0 || unknownCount > 0
  const counts = [`共 ${planned} 筆`]
  if (cancelled) counts.push('已取消續送')
  else if (parentCancelled) counts.push('部分已取消')
  if (workingCount) counts.push(`掛單中 ${workingCount} 筆`)
  if (queued) counts.push(`已預約 ${queued} 筆`)
  if (result.filled_count) counts.push(`全數成交 ${result.filled_count} 筆`)
  if (unknown) counts.push(unknownCount ? `待確認 ${unknownCount} 筆` : '部分委託待確認')
  if (result.partial_cancelled_count) counts.push(`部分成交後撤銷 ${result.partial_cancelled_count} 筆`)
  if (result.cancelled_count) counts.push(`已取消 ${result.cancelled_count} 筆`)
  if (result.rejected_count) counts.push(`遭拒單 ${result.rejected_count} 筆`)
  if (!parentCancelled && result.skipped_count) counts.push(`尚未送出 ${result.skipped_count} 筆`)
  const summary = counts.join('｜')
  const booked = filled == null ? '成交股數待核對' : `已成交 ${shares(filled)}`
  const quantities = `${booked}，${workingText(working)}`
  const schedule = queued ? parentCancelled ? '仍有預約委託，符合條件時會自動送出。'
    : `預約部分預計於 ${result.scheduled_open_tw || nextOpen || '下次開盤'} 自動送出。` : ''
  const paused = !parentCancelled && result.aborted_reason && !unknown && !resume ? '本次送單已中止。' : ''
  const reconcile = cancelled ? '剩餘成分股不會再送出，已送出的委託與成交紀錄仍保留。'
    : resume ? '系統會自動核對委託與圈存，符合條件才會續送，整籃確認後才會解除警示。'
    : unknown || parentCancelled ? '系統會自動核對，確認委託結果後才會解除警示。'
    : warning ? '系統會自動核對成交，對帳不會重新送出已終止的委託。'
    : '系統會自動核對成交回報。'
  const guidance = schedule + paused + reconcile + `請至${orderCheckPlace(account)}核對委託與成交${pending || warning ? '，勿重複下單' : ''}。`
  // The same basket budget is repeated on each queued buy. It is not additive.
  const budget = cancelled ? undefined : result.compensations?.find(c => c.basket_budget_usd != null)?.basket_budget_usd
  return {
    etfId: result.etf_id, replay: result.idempotent_replay, rows, summary, quantities, guidance,
    workingCount, budget, warning, pending, unknown, cancelled, resumable: resume, queued, unknownCount,
    requiresReconciliation: unknown || requiresReconciliation,
  }
}

export type EtfPanelReceipt = ReturnType<typeof etfReceipt> & { pendingKey?: string }

// Cancelling a sale may also cancel dependent buys. Retire the affected
// schedule as a whole, leaving the independent submission guard intact.
export function receiptAfterEtfCancel(current: EtfPanelReceipt | null, original: EtfPanelReceipt | null,
  changed: boolean, compId?: string) {
  if (!changed || !current || current !== original) return current
  if (!compId) return current.queued || current.resumable ? null : current
  if (!current.queued) return current
  const queued = current.rows.filter(({ leg }) => isQueuedEtfLeg(leg))
  const unrelated = queued.length === current.queued && queued.every(({ leg }) =>
    leg.compensation_id && leg.compensation_id !== compId)
  return unrelated ? current : null
}
