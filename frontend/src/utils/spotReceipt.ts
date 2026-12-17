import type { BrokerType, CurrencyType, OrderRecord, SpotOrderResult, SpotPreviewResult, SpotSplitExpectation, TifType } from '../types'
import { queueHintText, twSpotSchedule } from './compStatus.ts'
import { accountCurrency, fmtMoney, fmtSignedMoney, isPaperAccount, isTwAccount } from './format.ts'
import { brokerWord, orderCheckPlace } from './marketCopy.ts'
import { orderNotice } from './orderNotice.ts'
import { isSpotOutcomeUnknown } from './requestErrors.ts'

interface SpotTicket extends Partial<SpotSplitExpectation> {
  account: BrokerType
  symbol: string
  action: 'BUY' | 'SELL'
  quantity: number
  order_type?: 'LMT' | 'MKT'
  tif?: TifType
  nextOpen?: string
}

export interface SpotOrderReceipt {
  message: string
  detailed: boolean
  unknown: boolean
  definitelyUnsent?: boolean
  spotSharesToVerify?: number
}

// A queued TW sale has two explicit zeroes. Never infer "sell now" from the ticket quantity.
export function confirmedSpotSplit(
  preview: SpotPreviewResult, action: SpotTicket['action'], tw: boolean
): Partial<SpotSplitExpectation> | null {
  if (!tw || action !== 'SELL' || !preview.sufficient_shares) return {}
  const { immediate_quantity: immediate, t1_deferred_quantity: deferred } = preview
  if (immediate == null || deferred == null || !Number.isSafeInteger(immediate) || !Number.isSafeInteger(deferred) ||
      immediate < 0 || deferred < 0) return null
  const expected: SpotSplitExpectation = {
    expected_immediate_shares: immediate,
    expected_deferred_shares: deferred,
  }
  if (deferred > 0) {
    const date = preview.scheduled_open_tw?.trim().match(/^\d{4}-\d{2}-\d{2}/)?.[0] || preview.target_et_date?.trim()
    if (!date || !/^\d{4}-\d{2}-\d{2}$/.test(date)) return null
    expected.expected_deferred_trade_date = date
  }
  return expected
}

export function spotPreviewAmounts(preview: SpotPreviewResult | null, action: SpotTicket['action'], ccy: CurrencyType) {
  const net = preview?.fees.net_settlement_usd
  const payable = action === 'BUY' || (net != null && net < 0)
  const pnl = action === 'SELL' ? preview?.estimated_realized_pnl_usd : null
  const signed = (value: number) => value === 0 ? fmtMoney(value, ccy, 2) : fmtSignedMoney(value, ccy, 2)
  return {
    payable,
    label: action === 'BUY' ? '實扣' : payable ? '應付' : '實拿',
    net: net == null ? '—' : signed(action === 'BUY' ? -net : net),
    pnl: pnl == null ? null : signed(pnl),
  }
}

// The cash gate may reserve more than the discounted debit. Keep the same
// amounts and labels in the fee card, confirmation and insufficient-cash notice.
export function spotBuyReserveSummary(preview: SpotPreviewResult | null, action: SpotTicket['action'], ccy: CurrencyType) {
  if (!preview || action !== 'BUY' || ccy !== 'TWD') return null
  const net = preview.fees.net_settlement_usd
  const reserve = preview.buy_cash_reserve_usd ?? preview.effective_required_usd
  if (reserve == null || !(reserve > net)) return null

  const available = preview.effective_free_cash_usd ?? preview.broker_cash_usd
  const money = (value: number) => fmtMoney(value, ccy, Number.isInteger(value) ? 0 : 2)
  const rows = [
    ['預估成交實扣（依設定折數）', money(net)],
    ['風控交割預留（含法定最低費）', money(reserve)],
    ['目前可用餘額', money(available)],
  ] as const
  return { available, rows, text: rows.map(([label, value]) => `${label}：${value}`).join('\n') }
}

const shares = (n: number) => `${n.toLocaleString('zh-TW')} 股`
const filledShares = (o: OrderRecord) => o.filled_quantity ?? (o.status === 'filled' ? o.quantity : undefined)

export function spotSellNotice(
  preview: SpotPreviewResult, quantity: number, tw: boolean, orderType?: SpotTicket['order_type'], tif?: TifType
) {
  if (!preview.sufficient_shares) {
    const reason = orderNotice(preview.insufficient_shares_reason, undefined, '可賣股數不足。')
    const action = reason.includes('請') ? '' : '請核對可賣股數並調整賣出數量。'
    return `目前無法送單，系統不會自動排程。${reason.replace(/。$/, '')}。${action}`
  }
  const deferred = preview.t1_deferred_quantity ?? 0
  if (!tw || deferred <= 0) return ''
  const immediate = preview.immediate_quantity ?? Math.max(quantity - deferred, 0)
  const when = twSpotSchedule(preview, orderType, tif)
  const now = immediate ? `確認後立即送出 ${shares(immediate)}` : '全數預約，立即送出 0 股'
  return `${now}。今日買進的 ${shares(deferred)} 將預約於 ${when} 自動送出。請核對股數與送單時間。`
}

function deferredReceipt(result: SpotOrderResult, deferred: number, immediate: number, ticket: SpotTicket) {
  const comp = result.compensation
  const when = twSpotSchedule(comp, ticket.order_type, ticket.tif, ticket.expected_deferred_trade_date)
  // A replay can include the current state of the original reservation.
  if (comp?.status === 'executed') return `原預約的 ${shares(deferred)} 已送出，系統會自動核對成交。請至歷史委託查詢結果。`
  if (comp?.status && !['queued', 'processing', 'resting_limit'].includes(comp.status)) {
    return `原預約的 ${shares(deferred)} 已不在預約佇列，系統不會按原排程送出。請核對預約紀錄。`
  }
  const full = immediate === 0 ? '本次全數預約。' : ''
  return `${full}今日買進的 ${shares(deferred)} 已預約賣出，系統預計於 ${when} 自動送出。請核對預約紀錄，勿重複預約或下單。`
}

// failed_quantity can include withdrawn, rejected or unresolved shares. Only
// infer unsent shares on old receipts, after removing every known outcome.
function spotOutcomes(result: SpotOrderResult, legs: OrderRecord[], immediate: number, unknown: boolean) {
  const summary = result.execution_summary
  const blocks = result.blocked ?? []
  const rejected = legs.filter(o => o.status === 'rejected' || (o.status === 'cancelled' && o.reject_category))
  const cancelled = legs.filter(o => o.status === 'expired' || (o.status === 'cancelled' && !o.reject_category))
  const singleFilled = legs.length === 1 && (result.split_legs_count ?? 1) === 1
    ? summary?.executed_quantity ?? result.filled_quantity : undefined
  const unfilled = (o: OrderRecord) => Math.max(0, o.quantity - (filledShares(o) ?? singleFilled ?? 0))
  const canceledQty = summary?.canceled_shares ?? cancelled.reduce((n, o) => n + unfilled(o), 0)
  const rejectedQty = summary?.rejected_shares ?? rejected.reduce((n, o) => n + unfilled(o), 0)
  const blockedQty = summary?.blocked_shares ?? blocks.reduce((n, b) => n + (b.quantity ?? 0), 0)
  const pending = summary?.unknown_shares ?? 0
  const accounted = canceledQty + rejectedQty + blockedQty + (summary?.unsent_shares ?? 0) + pending
  const failed = result.failed_quantity ?? (result.sent_quantity != null && !result.queued ? immediate - result.sent_quantity : accounted)
  const other = Math.max(0, failed - accounted)
  const lines: string[] = []
  if (canceledQty > 0) {
    lines.push(summary?.canceled_shares != null ? `已撤銷 ${shares(canceledQty)}。` : `${shares(canceledQty)}未成交，已撤銷。`)
  }
  if (summary?.rejected_shares != null) {
    if (rejectedQty > 0) {
      const reasons = rejected.map(leg => orderNotice(leg.note, leg, '')).filter(Boolean)
      lines.push(`遭拒單 ${shares(rejectedQty)}。${[...new Set(reasons)].join('、')}`)
    }
  } else {
    for (const leg of rejected) {
      if (unfilled(leg)) lines.push(`${shares(unfilled(leg))}遭拒單。${orderNotice(leg.note, leg, '')}`)
    }
  }
  if (summary?.blocked_shares != null) {
    if (blockedQty > 0) {
      const reasons = blocks.map(block => orderNotice(block.reason, result.order ?? undefined, '')).filter(Boolean)
      lines.push(`送單前攔截 ${shares(blockedQty)}。${[...new Set(reasons)].join('、')}`)
    }
  } else {
    for (const block of blocks) {
      lines.push(`${block.quantity ? shares(block.quantity) : '委託'}遭攔截，未送出。${orderNotice(block.reason, result.order ?? undefined, '')}`)
    }
  }
  if (summary?.unsent_shares) lines.push(`尚未送出 ${shares(summary.unsent_shares)}。`)
  if (pending > 0) lines.push(`即時委託待確認 ${shares(pending)}。`)
  if (other > 0) {
    if (unknown) lines.push(`${shares(other)}送出結果待確認。`)
    else if (result.cancelled) lines.push(`${shares(other)}未成交，已撤銷。`)
    else if (summary?.unsent_shares == null) lines.push(`${shares(other)}委託未送出。`)
  }
  return { lines, failed }
}

// The top-level order aliases the first split leg. Never count it twice, or include
// the reserved notional/estimated fees of unfilled legs in a booking.
function booking(result: SpotOrderResult, legs: OrderRecord[], split: boolean) {
  const summary = result.execution_summary
  const quantities = legs.map(filledShares).filter(n => n != null)
  const total = quantities.length ? quantities.reduce((sum, n) => sum + n, 0) : undefined
  const executed = summary?.executed_quantity ?? result.filled_quantity ?? total
  // A legacy single order may report the quantity only on the envelope.
  const rows = !split && executed ? legs : legs.filter(o => (filledShares(o) ?? 0) > 0)
  const complete = rows.length > 0 && (!split || total === executed)
  const booked = (field: 'notional_usd' | 'booked_fee_usd') =>
    complete && rows.every(o => Number.isFinite(o[field])) ? rows.reduce((sum, o) => sum + o[field], 0) : undefined
  return {
    executed,
    principal: summary?.booked_notional_usd ?? booked('notional_usd'),
    fee: summary?.booked_fee_usd ?? booked('booked_fee_usd'),
  }
}

export function spotReceipt(result: SpotOrderResult, ticket: SpotTicket): SpotOrderReceipt {
  const { account, action, symbol, quantity, nextOpen } = ticket
  const ccy = accountCurrency(account)
  const tw = isTwAccount(account)
  const money = (n?: number) => n != null && Number.isFinite(n) ? fmtMoney(n, ccy, 2) : '待核對'
  const verb = action === 'BUY' ? '買進' : '賣出'
  const requested = result.requested_quantity ?? quantity
  const order = result.order
  const legs = result.split_orders?.length ? result.split_orders : order ? [order] : []
  const count = Math.max(result.split_legs_count ?? 0, legs.length)
  const split = count > 1
  const unknown = isSpotOutcomeUnknown(result)
  const definitelyUnsent = !unknown && result.definitely_unsent === true
  const summary = result.execution_summary
  const comp = result.compensation
  const locked = (result.wait_code || comp?.wait_code) === 't1_locked' ||
    (tw && action === 'SELL' && comp && (definitelyUnsent || unknown || result.immediate_quantity != null))
  const deferred = result.t1_deferred_quantity ??
    (locked ? comp?.quantity ?? Math.max(requested - (result.immediate_quantity ?? 0), 0) : 0)
  const immediate = result.immediate_quantity ?? Math.max(requested - deferred, 0)
  const reserved = comp || result.queued || (!definitelyUnsent && !unknown)
  const reservation = deferred > 0 && reserved ? deferredReceipt(result, deferred, immediate, ticket) : ''
  const label = `${verb} ${shares(requested)} ${symbol}${split ? `（拆為 ${count} 筆）` : ''}`
  if (definitelyUnsent) {
    const reasons = result.blocked?.map(block => orderNotice(block.reason, undefined, '')).filter(Boolean)
    const reason = reasons?.length ? [...new Set(reasons)].join('、') : orderNotice(result.message || result.detail, undefined, '')
    const lines = [label, `即時委託 ${shares(immediate)} 確定未送至券商。`, reason, reservation]
    return { message: lines.filter(Boolean).join('\n'), detailed: true, unknown: false, definitelyUnsent: true }
  }
  const outcomes = spotOutcomes(result, legs, immediate, unknown)
  const failure = Boolean(result.partial_failure || result.partially_sent || result.failed_quantity || outcomes.lines.length)
  const reason = legs.some(o => o.status === 'needs_review') ? '' : orderNotice(result.message, order ?? undefined, '')
  const routine = (message: string) => ({ message, detailed: false, unknown })
  const { executed, principal, fee } = booking(result, legs, split)
  const partial = legs.some(o => o.status === 'partially_filled') || (executed != null && executed > 0 && executed < immediate)

  if (!deferred && !summary && !partial && !failure && !unknown) {
    if (result.queued) {
      const hint = queueHintText({
        ...comp, order_type: comp?.order_type ?? ticket.order_type, tif: comp?.tif ?? ticket.tif,
      }, nextOpen || (tw ? '' : '下次開盤'), tw ? 'TW' : 'US')
      return routine(`${tw ? '已排入預約佇列' : '已排入開盤補償佇列'}，${label}（${orderNotice(hint)}）。請核對預約紀錄，勿重複下單。`)
    }
    if (order?.status === 'rejected') return routine(`委託已遭${brokerWord(account)}拒單，請至歷史委託檢查原因。`)
    if (order?.status === 'cancelled' || result.cancelled) return routine('委託已撤銷，請至歷史委託確認狀態。')
    if (!executed && !result.filled && order?.status !== 'filled') {
      if (result.submitted || order?.status === 'submitted' || order?.status === 'cancel_pending') {
        return routine(isPaperAccount(account) ? `已掛出模擬限價單：${label}（待模擬撮合成交）`
          : `已送出委託至券商：${label}（等待交易所成交回報後入帳）`)
      }
      return routine('已送出委託請求，請至歷史委託確認狀態。')
    }
  }

  // immediate_quantity is the plan, not proof of submission after a block or timeout.
  const sent = result.sent_quantity ?? (deferred && !result.queued && !failure && !unknown ? immediate : undefined)
  const lines = [label]
  if (deferred > 0 && immediate > 0) {
    if (sent === immediate) lines.push(`已立即送出 ${shares(immediate)}。`)
    else lines.push(`原定立即送出 ${shares(immediate)}${sent ? `，其中已送出 ${shares(sent)}` : ''}。`)
  } else if (sent) lines[0] += `，已送出 ${shares(sent)}`
  if (summary || partial || executed != null || result.filled) {
    const qty = executed ?? (result.filled ? immediate : undefined)
    const tentative = legs.some(o => o.tentative_fill_price) ? '（成交價暫估）' : ''
    const filled = qty == null ? '成交股數待核對' : qty === 0 ? '尚無成交紀錄' : `已成交 ${shares(qty)}`
    if (qty === 0 && (summary?.estimate_unavailable || unknown)) lines.push(`${filled}。`)
    else lines.push(`${filled}，已入帳本金 ${money(principal)}${tentative}，已入帳手續費 ${money(fee)}。`)
    if (!deferred && qty === requested && !failure && !unknown && !tentative && principal != null && fee != null) {
      lines.push(action === 'BUY' ? `實扣 ${money(principal + fee)}`
        : principal < fee ? `應付 ${money(fee - principal)}` : `實拿 ${money(principal - fee)}`)
    }
  }

  // Only working shares have an estimated settlement. Failed or cancelled shares
  // are outside this amount, even if the response contains just one surviving leg.
  const cancelled = result.cancelled || (!split && order?.status === 'cancelled')
  const workingTotal = sent ?? (outcomes.failed > 0 ? immediate - outcomes.failed : undefined) ??
    (!split ? order?.quantity : undefined) ?? (!unknown && !failure ? immediate : undefined)
  const remaining = summary?.remaining_quantity ?? (cancelled ? 0 :
    workingTotal != null && executed != null ? Math.max(workingTotal - executed, 0) : undefined)
  if (summary || partial || (failure && sent) || (split && executed)) {
    const left = remaining == null ? '剩餘委託股數待核對' : `剩餘委託 ${shares(remaining)}`
    const estimate = summary?.estimated_remaining_settlement_usd
    if (summary?.estimate_unavailable) lines.push(`${left}，預估交割金額待券商確認。`)
    else if (remaining === 0 && (estimate == null || unknown || deferred)) lines.push(`${left}。`)
    else {
      const payable = action === 'BUY' || (estimate != null && estimate < 0)
      lines.push(`${left}，預估交割${payable ? '應付' : '應收'} ${money(estimate == null ? undefined : Math.abs(estimate))}。`)
    }
    if (!summary && !split && order?.note && !failure && order.status !== 'needs_review') {
      const note = orderNotice(order.note, order, '')
      if (note && note !== reason) lines.push(note)
    }
  }
  lines.push(...outcomes.lines)
  if (!outcomes.lines.length && cancelled) lines.push('未成交部分已撤銷。')
  if (failure && !outcomes.lines.length && !cancelled && !unknown) lines.push('部分委託未完成。')
  if (reason && (failure || unknown) && !summary?.canceled_shares && !lines.some(line => line.includes(reason))) {
    lines.push(reason)
  }
  if (reservation) lines.push(reservation)
  if (unknown) {
    lines.push(`${deferred ? '即時委託' : '部分或全部委託'}結果不明。系統會自動核對，確認後才會解除警示。請先檢查${orderCheckPlace(account)}，切勿重複送單。`)
  } else if (failure) {
    lines.push('系統會自動核對成交，不會因對帳而重新送出未完成的股數。請至歷史委託核對成交與剩餘委託。')
  } else if ((partial || remaining) && !deferred) {
    lines.push('系統會自動核對後續成交。請至歷史委託查看進度，勿重複下單。')
  } else if ((summary || split) && !deferred) {
    lines.push('系統會自動核對成交回報。請至歷史委託確認每筆成交明細。')
  }
  const spotSharesToVerify = summary?.unknown_shares
    ? immediate - (summary.blocked_shares ?? 0) - (summary.unsent_shares ?? 0) : undefined
  return {
    message: lines.join('\n'), detailed: Boolean(summary || partial || failure || unknown || split || deferred),
    unknown, spotSharesToVerify,
  }
}
