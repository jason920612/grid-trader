import type { OrderRecord } from '../types'
import { orderNotice } from './orderNotice.ts'

const unresolvedStatuses = new Set<OrderRecord['status']>([
  'pending_submit', 'unknown', 'needs_review', 'cancel_pending', 'submitted', 'partially_filled',
])

// Only settled history is capped. Keep the incoming order within each group.
export function visibleOrders(orders: OrderRecord[]) {
  const pinned: OrderRecord[] = []
  const terminal: OrderRecord[] = []
  for (const order of orders) {
    if (order.tentative_fill_price || order.pricing_requires_deals || unresolvedStatuses.has(order.status)) pinned.push(order)
    else if (terminal.length < 25) terminal.push(order)
  }
  return [...pinned, ...terminal.slice(0, Math.max(25 - pinned.length, 15))]
}

const pendingPrice = {
  lbl: '成交價待確認',
  cls: 'bg-amber-500/20 text-amber-300',
  note: '已按暫估均價入帳。系統會自動核對券商正式成交價，你也可以依成交明細確認價格與手續費。',
}

function isCancelReview(o: OrderRecord) {
  if (o.status !== 'needs_review') return false
  if (o.review_kind != null) return o.review_kind === 'cancel_unverified'
  if (o.pricing_requires_deals || o.tentative_fill_price) return false
  // Older notes append each new finding. A past cancellation request alone proves nothing.
  const latest = o.note?.split(/[|｜]/).at(-1) ?? ''
  return /(?:未|未能|無法)確認撤[單銷]/.test(latest) ||
    /撤[單銷](?:結果|狀態|與成交數量)?(?:尚未確認|未確認|待確認|待核對|不明|無法確認)/.test(latest) ||
    /\b(?:unverified_cancel|cancel_unverified)\b/i.test(latest)
}

function reviewNotice(o: OrderRecord, remaining: number, cancelReview: boolean, retryReview: boolean) {
  if (cancelReview && remaining > 0) {
    const scheduled = retryReview && o.next_cancel_retry_at?.trim() && !o.manual_fill_reversed && o.last_fractional_qty == null
    const retry = scheduled
      ? '系統會自動查詢，確認仍有掛單後再重試撤單。'
      : '系統會自動核對回報，目前無法確認會自動重試撤單。'
    const action = retryReview && !scheduled
      ? '請先核對券商掛單與成交，確認仍需撤單時再按「重新查詢並撤單」。'
      : '請至券商核對掛單與成交。'
    return `尚有 ${remaining.toLocaleString('zh-TW')} 股未確認撤銷。${retry}${action}`
  }
  if (o.review_kind === 'price_conflict') {
    return '券商回報的成交價不一致。系統會自動核對逐筆成交，確認後才會更新價格並解除警示。請先查閱券商成交明細，勿重複下單。'
  }
  if (o.review_kind === 'deal_anomaly' || o.pricing_requires_deals) {
    return '券商成交明細不完整或有出入。系統會自動核對逐筆成交，資料齊全且一致後才會解除警示。請先核對成交股數與金額，勿重複下單。'
  }
  if (o.status !== 'needs_review') return
  if (o.review_kind === 'tentative_price' || o.tentative_fill_price) {
    return '成交價暫用估算值。系統收到正式成交明細後會自動核對並更新價格。請先核對成交均價與手續費，勿重複下單。'
  }
  return '委託回報仍待確認。系統會自動核對，資料不足時仍需人工確認。請先核對掛單與成交明細，勿重複下單。'
}

export function orderRowState(o: OrderRecord, now = Date.now()) {
  const tentative = o.status === 'filled' && Boolean(o.tentative_fill_price)
  const filled = o.filled_quantity ?? (o.status === 'filled' ? o.quantity : 0)
  const full = o.status === 'filled' || (filled === o.quantity && o.quantity > 0)
  const created = Date.parse(o.created_at)
  const staleSubmit = o.status === 'pending_submit' && (!Number.isFinite(created) || now - created >= 60_000)
  const canResolve = tentative || o.status === 'needs_review' || o.status === 'unknown' ||
    o.status === 'cancel_pending' || staleSubmit
  const cancelReview = isCancelReview(o)
  const brokerId = o.broker_order_id?.trim()
  const retryReview = cancelReview && filled < o.quantity && Boolean(brokerId && !/^(MANUAL|REJ)-/i.test(brokerId))
  const canCancel = retryReview || o.status === 'submitted' || o.status === 'partially_filled' || o.status === 'cancel_pending'
  const notice = reviewNotice(o, o.quantity - filled, cancelReview, retryReview)
  // A historical note may still contain the old retry prompt after the review reason changed.
  const note = notice || o.note?.includes('重新查詢並撤單')
    ? o.note?.split(/[|｜]/).filter(part => !/撤單|撤銷|取消委託/.test(part)).join('｜')
    : o.note

  const badges: Record<OrderRecord['status'], { lbl: string; cls: string; note?: string }> = {
    pending_submit: { lbl: '送單中', cls: 'bg-amber-500/20 text-amber-300' },
    submitted: { lbl: '委託中', cls: 'bg-amber-500/20 text-amber-300' },
    partially_filled: { lbl: `部分成交 (${filled}/${o.quantity})`, cls: 'bg-sky-500/20 text-sky-300' },
    cancel_pending: { lbl: '撤單確認中', cls: 'bg-purple-500/20 text-purple-300' },
    unknown: { lbl: '狀態不明(待查)', cls: 'bg-[#F23645]/25 text-[#F23645]' },
    needs_review: { lbl: '待核對', cls: 'bg-[#F23645]/25 text-[#F23645]' },
    filled: tentative ? pendingPrice : { lbl: '已成交', cls: 'bg-[#00B578]/20 text-[#00B578]' },
    cancelled: { lbl: '已撤單', cls: 'bg-[#22252C] text-[#848E9C]' },
    rejected: { lbl: '拒單', cls: 'bg-[#F23645]/20 text-[#F23645]' },
    expired: { lbl: `收盤失效 (已成交 ${filled}/${o.quantity})`, cls: 'bg-[#22252C] text-[#848E9C]' },
  }
  const badge = badges[o.status] ?? badges.unknown
  return {
    badge: notice ? { ...badge, note: notice } : badge,
    note: orderNotice(note, o, notice || !note ? '' : '備註無法顯示，請核對委託、成交及餘額。'),
    filled, full, canResolve, retryReview, canCancel,
  }
}

// Cancel replies can carry a newer review reason than the row that opened the dialog.
export function cancelReplyNotice(message: unknown, order: OrderRecord) {
  const text = orderNotice(message, order, '')
  const detail = text.replace(/[^。！？]*(?:重新查詢並撤單|確認仍有掛單後自動重試)[^。！？]*[。！？]?/g, '')
  if (detail === text || (order.status !== 'needs_review' && !text.includes('重新查詢並撤單'))) return text
  return detail + (orderRowState(order).badge.note || '請至券商核對掛單與成交。')
}
