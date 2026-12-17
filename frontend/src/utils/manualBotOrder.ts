import { api, getUnresolvedUnknownOrders, type OrderExpectation } from '../api.ts'
import type { BotItem, BotManualOrderResult, BrokerType, ManualCompensation, ManualOrderLeg, QueuedCompensationOrder, TrancheState } from '../types'
import { activeCompStatuses, queueHintText } from './compStatus.ts'
import { dispatchCompensationId, reportedBasket } from './etfPlan.ts'
import { isTwAccount } from './format.ts'
import { nextExecutionFallback, orderCheckPlace } from './marketCopy.ts'
import { orderNotice } from './orderNotice.ts'
import { beginOrderSubmission } from './orderSubmissionGuard.ts'
import { manualOrderIssue } from './requestErrors.ts'

type BasketSize = { sell_ratio_pct?: number; budget_usd?: number }

// Capture the plan before dispatch. A timeout has no receipt to tell us
// whether a TW stock or a constituent was split into common and odd lots.
export function manualBotExpectation(
  bot: BotItem, action: 'BUY' | 'SELL', size?: BasketSize
): OrderExpectation {
  const next = bot.tranches.find(t => t.status === 'waiting' && (!bot.custom_etf_id || !t.etf_fired_date))
  const shares = action === 'SELL' ? bot.total_shares
    : next ? Math.max(1, next.planned_shares - next.filled_shares) : 1
  if (!bot.custom_etf_id) return { manualSharesToVerify: shares }

  const holdings = bot.etf_constituents ?? []
  const buyLegs = next?.etf_legs?.filter(l => l.planned_shares > l.filled_shares) ?? []
  const children = (action === 'SELL' ? holdings.filter(c => c.shares > 0)
    : size?.budget_usd || !buyLegs.length ? holdings.filter(c => c.target_weight_pct > 0)
    : buyLegs).map(({ symbol }) => ({ symbol }))
  const variable = size?.budget_usd != null || (size?.sell_ratio_pct ?? 100) < 100
  const total = action === 'BUY' && buyLegs.length
    ? buyLegs.reduce((sum, l) => sum + l.planned_shares - l.filled_shares, 0) : shares
  return {
    manualSharesToVerify: variable ? undefined : total,
    etf: { plannedCount: children.length, expectedMinChildren: children.length, children },
  }
}

// Use one complete representation for quantities. Python repeats the first
// order at the top level, and replays can also include split_orders.
function manualLegs(result: BotManualOrderResult): ManualOrderLeg[] {
  let legs: ManualOrderLeg[] = []
  for (const rows of [result.legs, result.split_orders, result.split_results, result.orders]) {
    if (Array.isArray(rows) && rows.length > legs.length) legs = rows
  }
  return legs.length ? legs.map(leg => leg.order ? { ...leg, ...leg.order } : leg) : result.order ? [result.order] : []
}

const shares = (quantity?: number) => quantity == null ? '' : ` ${quantity.toLocaleString('zh-TW')} 股`

function legNotice(leg: ManualOrderLeg) {
  const qty = shares(leg.quantity)
  switch (leg.status) {
    case 'filled': return `已成交${qty}`
    case 'submitted': return `已送出${qty}，等待成交`
    case 'partially_filled': {
      const filled = leg.filled_quantity ?? leg.filled_shares
      return filled == null || leg.quantity == null ? `已送出${qty}，部分成交`
        : `已成交${shares(filled)}，掛單中${shares(Math.max(0, leg.quantity - filled))}`
    }
    case 'rejected': {
      const detail = orderNotice(leg.message || leg.order?.reject_category || leg.order?.note, leg.order ?? undefined, '')
      // The refreshed retry flag supersedes queue promises in a cached rejection.
      const reason = leg.retry_queued === false
        ? detail.split(/[，。；]/).filter(part => part && !/排隊|排入|補買|續買/.test(part)).join('，') : detail
      return `遭拒單${qty}${reason ? `（${reason}）` : ''}${leg.retry_queued ? '，已排隊補買' : ''}`
    }
    case 'cancel_pending': return `撤單確認中${qty}`
    case 'cancelled': return `已撤銷${qty}`
    case 'expired': return `已失效${qty}`
    case 'queued': return `已排隊${qty}`
    default: return leg.status === 'failed' || leg.status === 'deferred' || leg.status?.startsWith('skipped')
      ? `未送出${qty}` : `委託狀態待核對${qty}`
  }
}

function nextDayCompensation(result: BotManualOrderResult) {
  const comp = result.compensation
  const locked = comp?.wait_code === 't1_locked' || comp?.intent_id?.endsWith('|t1') ||
    (result.idempotent_replay && result.t1_queued_quantity != null && comp?.status && !activeCompStatuses.has(comp.status))
  return result.t1_compensation ?? (locked ? comp : undefined)
}

function saleQuantities(result: BotManualOrderResult, legs: ManualOrderLeg[]) {
  const ids = new Set(legs.map(dispatchCompensationId).filter(Boolean))
  const next = nextDayCompensation(result) ?? (!legs.length && !result.etf_basket ? result.compensation : undefined)
  const today = result.today_compensation
  const remaining = today?.id && ids.has(today.id) ? 0 : today?.quantity ?? 0
  if (today?.id) ids.add(today.id)
  const deferred = next?.id && ids.has(next.id) ? 0 : next?.quantity ?? result.t1_queued_quantity ?? 0
  const total = legs.reduce((sum, leg) => sum + (leg.quantity ?? 0), remaining + deferred)
  return { total, immediateCount: legs.length + Number(remaining > 0) }
}

function reservationStatus(status: ManualCompensation['status']) {
  switch (status) {
    case 'executed': return '已執行'
    case 'cancelled_user': return '已手動取消'
    case 'cancelled':
    case 'cancelled_gap_chase':
    case 'cancelled_gap_drop': return '已取消'
    case 'expired':
    case 'expired_unfilled': return '已逾期'
    case 'failed': return '執行失敗'
    case 'processing': return '送單中'
    case 'resting_limit': return '等待限價'
    case 'queued': return '已排隊'
    default: return '狀態待核對'
  }
}

function todaySale(result: BotManualOrderResult) {
  const comp = result.today_compensation
  if (!comp) return ''
  const qty = shares(comp.quantity)
  if (comp.status === 'queued') return `已排隊今日續送賣出${qty}，可至預約清單取消。`
  const check = comp.status === 'executed' ? '請至歷史委託查看成交結果。' : '請至預約清單核對。'
  return `今日續送賣出${qty}${reservationStatus(comp.status)}。${check}`
}

function nextDaySale(result: BotManualOrderResult) {
  const comp = nextDayCompensation(result)
  const locked = comp && comp === result.compensation
  const status = comp?.status
  const quantity = comp?.quantity || result.t1_queued_quantity || (locked ? result.requested_quantity ?? result.quantity : undefined)
  if (status === 'executed') return `隔日預約已執行${shares(quantity)}，請至歷史委託查看成交結果。`
  if (status === 'cancelled_user' || status === 'cancelled') return `原隔日預約已取消${shares(quantity)}，不會再自動送出。`
  if (status === 'expired' || status === 'expired_unfilled' || status === 'failed') {
    return `原隔日預約已取消（${status === 'failed' ? '執行失敗' : '已逾期'}），不會再自動送出。請至歷史委託核對。`
  }
  if (status && !activeCompStatuses.has(status)) return '請至預約清單查看原隔日預約的最新狀態。'
  if (!status && !(Number(result.t1_queued_quantity) > 0) && !locked) return ''
  const scheduled = comp?.scheduled_open_tw?.trim()
  const clock = scheduled?.match(/\d{1,2}:\d{2}/)?.[0]
  const time = clock ?? (comp?.limit_price == null ? '09:00' : '08:30')
  const when = scheduled && clock && !/[a-z_]{3,}/i.test(scheduled)
    ? (scheduled.includes('次一交易日') ? scheduled : `次一交易日（${scheduled}）`)
    : `次一交易日 ${time}`
  const guidance = !status || status === 'queued' ? '可至預約清單取消。' : '可至預約清單查看進度。'
  return `隔日預約賣出${shares(quantity)}，已排入${when} 送出。${guidance}`
}

export function hasActiveEtfQueue(result: BotManualOrderResult) {
  if (!result.etf_basket || result.queued_shares === 0) return false
  if (result.queued_compensations) return result.queued_compensations.some(c => activeCompStatuses.has(c.status ?? ''))
  if (result.queued === false || result.queued_comp_ids?.length === 0) return false
  return Boolean(result.queued || result.queued_comp_ids?.length || result.queued_shares)
}

function etfQueueNotice(result: BotManualOrderResult, symbol: string, action: 'BUY' | 'SELL') {
  if (result.has_pending_gap_intent === true) {
    return `${symbol} 本批次已觸發，系統會在下一個可交易時段自動補買尚未送出的股數，並自動核對委託。請勿重複下單。`
  }
  if (!result.etf_basket) return ''
  const active = hasActiveEtfQueue(result)
  const verb = action === 'BUY' ? '補買預約' : '賣出預約'
  const rows = result.queued_compensations
  if (rows?.length) {
    const details = rows.map(c => {
      const state = !active && activeCompStatuses.has(c.status ?? '') ? '狀態待核對' : reservationStatus(c.status)
      return `${c.symbol ?? ''}${shares(c.quantity)}${state}`.trim()
    })
    const check = active ? '請勿重複下單，可至預約清單查看進度。' : '請至預約清單與歷史委託核對。'
    return `${symbol} ${verb}，${details.join('、')}。${check}`
  }
  if (!active) {
    if (!result.queued && !result.queued_comp_ids && !rows && result.queued_shares == null) return ''
    return `${symbol} 目前沒有待送出的${verb}，請至預約清單與歷史委託核對結果。`
  }
  const message = orderNotice(result.message, undefined, '')
  if (!result.idempotent_replay && message && /排隊|排入|預約|補買|續買/.test(message) && !/30 個交易日/.test(message)) {
    return /取消/.test(message) ? message : `${message} 可至預約／補償清單取消。`
  }
  const count = result.queued_comp_ids?.length || result.queued_count
  const size = [count ? `${count} 筆` : '', shares(result.queued_shares).trim()].filter(Boolean).join('，共 ')
  return `${symbol} 已自動排入${action === 'BUY' ? '補償續買' : verb}${size ? `（${size}）` : ''}，請勿重複下單。可至預約／補償清單取消。`
}

function skippedSaleNotice(result: BotManualOrderResult) {
  const symbols = new Set([...(result.skipped_halted_symbols ?? []), ...(result.skipped_symbols ?? [])]
    .filter(symbol => typeof symbol === 'string').map(symbol => symbol.trim()).filter(Boolean))
  // Older receipts describe skipped holdings only in the basket message.
  const detail = symbols.size ? `${[...symbols].join('、')} 因停牌或無有效報價，賣單未送出`
    : result.etf_basket && orderNotice(result.message, undefined, '').split(/[。；]/)
      .filter(part => /略過|停牌|暫停交易|不可出場|無報價|報價無法確認|未送出賣單|未賣出/.test(part))
      .map(part => part.replace(/^.*（(略過[^）]+)）$/, '$1').replace(/，請核對持股.*$/, ''))
      .join('。')
  return detail ? `${detail}。系統不會自動重送這些賣單，請於恢復報價後核對持股，再確認出場。` : ''
}

export function manualOrderNotice(result: BotManualOrderResult, bot: Pick<BotItem, 'symbol' | 'strategy_type'>,
  action: 'BUY' | 'SELL', accountId: BrokerType) {
  const { symbol } = bot
  const nextDay = nextDaySale(result)
  const continuation = todaySale(result)
  const skipped = action === 'SELL' ? skippedSaleNotice(result) : ''
  const queue = skipped && !hasActiveEtfQueue(result) ? '' : etfQueueNotice(result, symbol, action)
  const followUp = skipped + continuation + nextDay + queue
  const legs = manualLegs(result).filter(leg => !queue || leg.status !== 'queued')
    .map(leg => queue || result.retry_queued === false ? { ...leg, retry_queued: false } : leg)
  const mixed = legs.some(l => ['submitted', 'filled', 'partially_filled'].includes(l.status ?? '')) &&
    legs.some(l => ['rejected', 'cancelled', 'failed', 'deferred'].includes(l.status ?? '') || l.status?.startsWith('skipped'))
  if (queue && !mixed && !nextDay && !result.sent_quantity && !skipped) return queue
  const comp = result.compensation
  if (!followUp && comp?.status && !activeCompStatuses.has(comp.status)) {
    return `${symbol} 原預約${reservationStatus(comp.status)}${shares(comp.quantity)}，請至預約清單與歷史委託核對。`
  }
  if (!followUp && (result.event === 'classic_grid_exit_armed' || result.event === 'classic_grid_manual_exit' ||
      (bot.strategy_type === 'classic_grid' && result.message))) {
    return orderNotice(result.message, undefined, `已送出 ${symbol} 普通網格清倉指令，請核對歷史委託。`)
  }
  if (!followUp && result.queued && !result.etf_basket) {
    const market = isTwAccount(accountId) ? 'TW' : 'US'
    const hint = queueHintText(result.compensation, nextExecutionFallback(market), market)
    return `${symbol} 已排隊，${orderNotice(hint, undefined, '請核對預約清單。')}（未成交每日續掛，最長 30 個交易日）`
  }

  const details: string[] = []
  const sent = result.sent_quantity
  const requested = result.requested_quantity ?? (result.etf_basket && legs.length === 1 ? legs[0].quantity : undefined)
  const shortBasket = result.etf_basket && !nextDay && sent && requested && requested > sent
  const covered = result.failed_quantity && result.failed_quantity === result.today_compensation?.quantity
  const partial = !covered && (result.partial_failure || result.status === 'partial_failure' || result.failed_quantity || shortBasket)
  if (partial && !mixed && !skipped) {
    const failed = result.failed_quantity ?? (!nextDay && requested && sent && requested > sent ? requested - sent : undefined)
    if (sent && !(legs.length === 1 && legs[0].quantity === sent &&
        ['submitted', 'partially_filled', 'filled'].includes(legs[0].status ?? ''))) {
      details.push(`已送出${shares(sent)}`)
    } else if (legs.length) details.push(legs.map(legNotice).join('、'))
    details.push(failed ? `未送出${shares(failed)}` : '部分委託未送出')
  } else if (legs.length) {
    for (const leg of legs) details.push(`${result.etf_basket && leg.symbol ? leg.symbol + ' ' : ''}${legNotice(leg)}`)
  } else if (result.status && result.status !== 'queued') {
    details.push(legNotice({ ...result, quantity: result.quantity ?? result.sent_quantity }))
  } else if (result.sent_quantity) {
    details.push(`已送出${shares(result.sent_quantity)}`)
  } else if (nextDay && !continuation && result.queued && comp && comp !== nextDayCompensation(result) &&
      (!comp.id || comp.id !== result.t1_compensation?.id) && comp.wait_code !== 't1_locked') {
    details.push(`${reservationStatus(comp.status ?? 'queued')}${shares(comp.quantity)}`)
  } else if (result.etf_basket && !followUp) {
    details.push(orderNotice(result.message, undefined, '請至歷史委託核對成分股委託'))
  } else if (!followUp) details.push('委託狀態待核對')

  const label = action === 'BUY' ? '手動加碼' : '手動賣出'
  const today = details.length ? `${nextDay ? '今日' : ''}${details.join('、')}。` : ''
  const check = result.has_pending_gap_intent || skipped ? ''
    : mixed || partial ? '請至歷史委託核對各筆結果，勿重複送單。'
    : today.includes('待核對') ? '請至歷史委託核對。' : ''
  return `${symbol} ${label}，${today}${followUp}${check}`
}

export function etfBotBuyQueue(bot: Pick<BotItem, 'id' | 'custom_etf_id'>, rows: readonly QueuedCompensationOrder[],
  ids: readonly string[] = []) {
  return rows.filter(c => bot.custom_etf_id && c.source === 'bot' && c.bot_id === bot.id && c.action === 'BUY' &&
    (!c.custom_etf_id || c.custom_etf_id === bot.custom_etf_id) && (c.is_gap_fill || ids.includes(c.id)) &&
    activeCompStatuses.has(c.status))
}

export async function cancelEtfBotBuy(comp: QueuedCompensationOrder, accountId: BrokerType,
  refresh: () => Promise<void>, notify: (message: string) => void) {
  let message: string
  try {
    const result = await api.cancelCompensation(comp.id, accountId)
    if (result?.id !== comp.id || result.status !== 'cancelled_user' || result.ok === false || result.error) {
      throw new Error('尚未收到對應的取消回執。')
    }
    message = `${comp.symbol} 已永久取消此筆補買預約（不會於次一交易日自動重買）。已送出的委託仍保留。`
  } catch (error) {
    const reason = orderNotice(error, undefined, '')
    message = `${comp.symbol} 補買預約的取消結果尚未確認。${reason ? reason + ' ' : ''}系統會自動更新，請至預約清單確認。`
  }
  notify(message)
  await refresh().catch(() => notify(`${message} 機器人與預約清單尚未更新，系統會自動重試。`))
}

export function isBatchQueued(next: Pick<TrancheState, 'index' | 'etf_basket_id'> | undefined,
  buys: readonly Pick<QueuedCompensationOrder, 'leg_index' | 'etf_basket_id'>[]) {
  return buys.some(c => !next || c.leg_index == null || c.leg_index === next.index ||
    (c.etf_basket_id && c.etf_basket_id === next.etf_basket_id))
}

export function manualReceiptUnknown(result: BotManualOrderResult, previous?: OrderExpectation) {
  if (result.has_pending_gap_intent === true || manualOrderIssue(result)) return true
  if (result.etf_basket && (result.queued || result.queued_compensations?.length ||
    (result.idempotent_replay && result.queued_shares === 0))) return false
  if (!previous || result.event === 'classic_grid_exit_armed') return false
  const legs = manualLegs(result)
  const { total, immediateCount } = saleQuantities(result, legs)
  if (immediateCount < (previous.manualSplitCount ?? 0)) return true
  if (result.queued) return false
  // A same-key replay may contain only the first child recovered by the server.
  return (!legs.length && !result.compensation?.status && !result.t1_compensation?.status && !result.today_compensation?.status) ||
    legs.length < (previous.etf?.expectedMinChildren ?? 0) ||
    (previous.manualSharesToVerify != null && total !== previous.manualSharesToVerify) ||
    Boolean(previous.etf?.children.some(child => !legs.some(leg => leg.symbol === child.symbol)))
}

export function manualReceiptExpectation(original: Readonly<OrderExpectation>, result: BotManualOrderResult): OrderExpectation {
  if (!original.etf) {
    const legs = manualLegs(result)
    const { total, immediateCount } = saleQuantities(result, legs)
    const count = Math.max(immediateCount, result.split_legs_count ?? 0, original.manualSplitCount ?? 0)
    if (count > 1) return {
      manualSplitCount: count,
      manualSharesToVerify: Math.max(original.manualSharesToVerify ?? 0, result.requested_quantity ?? 0, total),
    }
  }
  // An initial basket receipt includes unsent siblings. A replay only lists
  // existing orders and must never shrink the original plan.
  if (original.etf && typeof result.planned_count === 'number') {
    const etf = reportedBasket(original.etf, result)
    const shares = result.legs?.reduce((sum, leg) => sum + leg.quantity, 0)
    return {
      etf,
      manualSharesToVerify: shares && result.legs?.length === etf.expectedMinChildren && !result.idempotent_replay
        ? Math.max(shares, original.manualSharesToVerify ?? 0) : original.manualSharesToVerify,
    }
  }
  if (result.idempotent_replay) return original
  const legs = result.legs?.filter(l => l.quantity > 0)
  if (legs?.length && original.etf) {
    const shares = legs.reduce((sum, l) => sum + l.quantity, 0)
    if (original.manualSharesToVerify && (shares < original.manualSharesToVerify ||
      original.etf.children.some(child => !legs.some(l => l.symbol === child.symbol)))) return original
    const children = legs.map(({ symbol }) => ({ symbol }))
    return {
      etf: { plannedCount: children.length, expectedMinChildren: children.length, children },
      manualSharesToVerify: shares,
    }
  }
  return result.requested_quantity && result.requested_quantity > 0 &&
    result.requested_quantity + (nextDayCompensation(result)?.quantity ?? result.t1_queued_quantity ?? 0) >= (original.manualSharesToVerify ?? 0)
    ? { manualSharesToVerify: Math.max(original.manualSharesToVerify ?? 0, result.requested_quantity) } : original
}

export async function submitManualBotOrder(bot: BotItem, action: 'BUY' | 'SELL', accountId: BrokerType, basket?: BasketSize) {
  const sig = `${accountId}:${bot.id}:${action}:${bot.total_shares}${basket ? `:${JSON.stringify(basket)}` : ''}`
  const summary = `${bot.symbol} ${action === 'BUY' ? '手動加碼' : '手動賣出'}`
  const submission = beginOrderSubmission('manual_bot', accountId, sig, 'man', summary, {
    ...manualBotExpectation(bot, action, basket), manualBotId: bot.id, manualAction: action,
    manualSymbol: bot.custom_etf_id ? undefined : bot.symbol,
  })
  const previous = getUnresolvedUnknownOrders().find(row => row.key === submission.key)
  const warning = `${bot.symbol} 手動委託結果不明，系統會自動核對。請先檢查${orderCheckPlace(accountId)}，切勿重複送單！`
  let result: BotManualOrderResult
  try {
    result = await api.manualOrder(bot.id, action, undefined, accountId, submission.key, basket)
  } catch (error) {
    const payload = submission.outcomePayload(error)
    if (!payload) {
      const { rejected, message } = submission.fail(error, warning)
      return { message: rejected ? `下單失敗：${message}` : `⚠️ ${message}` }
    }
    result = { ...payload, unknown: true }
  }
  // The final outcome supersedes any earlier submitted event or success message.
  const basketId = result?.etf_basket_id || result?.basket_id
  if (!result || (result.idempotency_key && result.idempotency_key !== submission.key) ||
    (basketId && previous?.etf?.basketId && basketId !== previous.etf.basketId)) {
    submission.markUnknown(warning)
    return { message: `⚠️ ${warning}` }
  }
  if (manualReceiptUnknown(result, previous)) {
    const issue = manualOrderIssue(result)
    const reason = issue === 'needs_review'
      ? `${bot.symbol} 手動委託結果不明，部分委託待核對。系統會自動核對，確認後解除警示。請先檢查${orderCheckPlace(accountId)}，切勿重複送單！`
      : warning
    const notice = result.has_pending_gap_intent || (action === 'SELL' && skippedSaleNotice(result))
      ? manualOrderNotice(result, bot, action, accountId) : ''
    const pending = result.has_pending_gap_intent && !issue
    submission.markUnknown(pending ? notice : reason + notice, original => {
      const plan = previous?.etf && result.planned_count == null ? original : manualReceiptExpectation(original, result)
      if (!plan.etf) return plan
      return { ...plan, etf: { ...plan.etf, basketId: basketId || plan.etf.basketId,
        pendingGapIntent: result.has_pending_gap_intent ?? plan.etf.pendingGapIntent } }
    })
    return { message: pending ? notice : `⚠️ ${reason}${notice || todaySale(result) + nextDaySale(result)}` }
  }
  submission.clear()
  return { result }
}
