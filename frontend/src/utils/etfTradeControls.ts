import type { CustomETFItem, CustomETFTradePreview, QueuedCompensationOrder } from '../types'
import { orderNotice } from './orderNotice.ts'

export function etfQuoteBlock(
  preview: Pick<CustomETFTradePreview, 'has_untradable' | 'has_untradable_quotes' | 'legs'> &
    Partial<Pick<CustomETFTradePreview, 'action'>>,
  action = preview.action
) {
  const missing = preview.legs.some(leg => {
    const needsQuote = action !== 'SELL' || leg.planned_shares > 0
    return needsQuote && (!Number.isFinite(leg.current_price) || leg.current_price <= 0)
  })
  if (!missing && !preview.has_untradable && !preview.has_untradable_quotes) return ''
  const reason = missing ? '部分成分股缺少有效報價' : '部分成分股的報價暫時無法用於交易'
  return `${reason}，暫時無法送單。系統會自動重新試算，報價恢復後請確認預覽再送單。`
}

export interface EtfCancelResult {
  etf_id?: string
  cancelled_count?: number
  cancelled_remainder_count?: number
  cancelled?: number | boolean
  resume_cancelled?: boolean
  has_pending_resume?: boolean
  queued_comps_count?: number
  error?: unknown
  ok?: boolean
  success?: boolean
  partial_failure?: boolean
  message?: string
  detail?: string
}

export function etfCancelOutcome(result: EtfCancelResult, etfId: string) {
  if (!result || (result.etf_id != null && result.etf_id !== etfId)) {
    throw new Error('取消回執與這檔 ETF 不符，請重新整理後核對。')
  }
  if (result.error || result.ok === false || result.success === false) {
    const detail = typeof result.error === 'string' ? result.error : result.detail || result.message
    throw new Error(orderNotice(detail, undefined, '尚未確認取消結果，請重新整理後核對。'))
  }
  // New servers split queue rows from resume_cancelled. Legacy cancelled
  // totals may include the plan, so never describe that total as order count.
  const queueCount = result.cancelled_count
  const remainder = result.cancelled_remainder_count ?? 0
  const total = typeof result.cancelled === 'number' ? result.cancelled : undefined
  if ([queueCount, total, remainder].some(n => n != null && (!Number.isSafeInteger(n) || n < 0)) ||
      (queueCount == null && total == null && result.cancelled_remainder_count == null &&
        typeof result.cancelled !== 'boolean' && typeof result.has_pending_resume !== 'boolean' &&
        typeof result.resume_cancelled !== 'boolean')) {
    throw new Error('未收到有效取消結果，請重新整理後核對預約與續送狀態。')
  }
  const retired = result.resume_cancelled === true
  // The aggregate also includes remainders. A stopped remainder does not
  // confirm the outcome of the order already sent to the broker.
  const count = queueCount ?? (total != null ? Math.max(0, total - remainder) : undefined)
  const changed = retired || remainder > 0 || (count != null ? count > 0 : result.cancelled === true)
  const remaining = result.has_pending_resume || (result.queued_comps_count ?? 0) > 0 || result.partial_failure
  const parts: string[] = []
  if (retired) parts.push('已取消原續送計畫。')
  if (remainder) parts.push(`已中止 ${remainder} 筆待核對委託的餘股續送。`)
  if (queueCount) parts.push(`已取消 ${queueCount} 筆預約委託。`)
  else if (count && !retired) parts.push(`已取消 ${count} 項預約或續送計畫。`)
  else if (!retired && !remainder && changed) parts.push('已確認取消操作。')
  else if (!changed) parts.push(count === 0 || result.cancelled === false || result.cancelled_remainder_count === 0
    ? '本次未取消任何項目。' : '本次取消筆數尚未確認。')
  if (result.has_pending_resume === true) parts.push('續送計畫仍有效，符合條件時可能自動送出。')
  if (result.has_pending_resume === false) parts.push('目前沒有待續送計畫。')
  if (result.queued_comps_count) parts.push(`仍有 ${result.queued_comps_count} 筆預約委託。`)
  if (result.partial_failure) parts.push('部分項目未能取消。')
  if (!retired && !remainder && result.has_pending_resume == null) parts.push('續送狀態待確認。')
  parts.push('已送出的委託不會一併撤銷。系統會自動更新，請核對預約清單與歷史委託。')
  return { message: parts.join(''), changed, remaining: Boolean(remaining),
    checkRetirement: !remaining && (retired || (!remainder && (result.has_pending_resume === false ||
      (result.resume_cancelled == null && queueCount == null && changed)))) }
}

export function etfTradeControls(
  action: CustomETFTradePreview['action'],
  etf: Pick<CustomETFItem, 'needs_review_count' | 'has_unclear_orders' | 'has_pending_resume' | 'has_cancellable_remainder'>,
  preview: Pick<CustomETFTradePreview, 'open_orders_count' | 'has_unclear_orders' | 'has_pending_resume' | 'queued_comps_count' | 'has_cancellable_remainder'> | null,
  comps: readonly Pick<QueuedCompensationOrder, 'action' | 'status'>[]
) {
  const processing = comps.some(c => c.status === 'processing')
  const queuedBuy = comps.some(c => c.action === 'BUY')
  // Older servers cannot distinguish confirmed open orders from those awaiting review.
  const unclear = preview?.has_unclear_orders ?? etf.has_unclear_orders ?? ((preview?.open_orders_count ?? 0) > 0)
  const pendingResume = Boolean(etf.has_pending_resume || preview?.has_pending_resume)
  const hasRem = Boolean(etf.has_cancellable_remainder || preview?.has_cancellable_remainder)
  const queued = Math.max(comps.length, preview?.queued_comps_count ?? 0)
  const sellBlock = unclear || etf.needs_review_count > 0 ? '尚有委託待核對，確認後才能賣出。'
    : processing ? '補償單處理中，請稍後再賣出。'
    : queuedBuy ? '請先取消排隊中的買進補償單，再進行賣出。' : ''
  const allowed = action === 'SELL' ? !sellBlock && etf.needs_review_count === 0
    : action === 'BUY' ? etf.needs_review_count === 0 && !processing
    : preview?.open_orders_count === 0 && queued === 0
  return {
    allowed, pendingResume, queued, sellBlock, hasRem,
    showCancel: hasRem || pendingResume || queued > 0,
    canCancel: hasRem || pendingResume || queued > comps.length || comps.some(c => c.status !== 'processing'),
  }
}
