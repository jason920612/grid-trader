import assert from 'node:assert/strict'
import { test } from 'node:test'
import { api, formatReconciledAlertSummary, getUnresolvedUnknownOrders, reconcilePendingUnknownOrders } from '../src/api.ts'
import { cancelEtfBotBuy, manualBotExpectation, manualOrderNotice, manualReceiptUnknown, submitManualBotOrder } from '../src/utils/manualBotOrder.ts'
import { beginOrderSubmission } from '../src/utils/orderSubmissionGuard.ts'
import { mockStorage } from './mockStorage.ts'

const stock = { id: 'bot', symbol: '2330', total_shares: 2000, tranches: [] }
const fund = {
  ...stock, symbol: 'TEST', custom_etf_id: 'fund', total_shares: 0,
  tranches: [{ status: 'waiting', planned_shares: 12, filled_shares: 0, etf_legs: [
    { symbol: 'AAA', planned_shares: 10, filled_shares: 0 },
    { symbol: 'BBB', planned_shares: 2, filled_shares: 0 },
  ] }],
}
const sale = { bot_id: stock.id, symbol: stock.symbol, action: 'SELL', quantity: 1000, status: 'submitted' }
const refill = { id: 'gap', bot_id: fund.id, source: 'bot', symbol: 'AAA', action: 'BUY', status: 'queued',
  is_gap_fill: true, quantity: 10, etf_basket_id: 'batch' }

function clock(t) {
  mockStorage(t)
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  return () => { now += 16_000 }
}

test('R29 before the manual buy receipt arrives, a reload recovers the actual gap queue after a failed read', async t => {
  const advance = clock(t)
  let finish
  const response = new Promise(resolve => { finish = resolve })
  let rows
  t.mock.method(globalThis, 'fetch', async (url, init) => {
    if (init.method === 'POST') return response
    assert.ok(url.endsWith('/api/compensation'))
    return rows ? Response.json(rows) : new Response('', { status: 503 })
  })
  const submission = submitManualBotOrder(fund, 'BUY', 'paper_tw')
  const page = await import('../src/api.ts?reload-manual-buy')
  const [record] = page.getUnresolvedUnknownOrders()
  assert.equal(record.manualBotId, fund.id)
  const rejected = ['AAA', 'BBB'].map((symbol, i) => ({
    idempotency_key: record.key + '|order:' + i, bot_id: fund.id, symbol, action: 'BUY',
    quantity: i ? 2 : 10, status: 'rejected', etf_basket_id: 'batch',
  }))
  const poll = async () => page.reconcilePendingUnknownOrders('paper_tw', rejected, [],
    await page.api.getCompensationOrders('paper_tw').catch(() => null))
  advance()
  assert.deepEqual(await poll(), [])
  rows = rejected.map(o => ({ ...refill, etf_basket_id: undefined, symbol: o.symbol, id: o.symbol, quantity: o.quantity,
    intent_id: record.key + '|gap:' + o.symbol }))
  const result = await poll()
  assert.deepEqual(result.map(r => r.record.key), [record.key])
  assert.match(formatReconciledAlertSummary(result), /已轉自動補買排隊/)
  assert.doesNotMatch(formatReconciledAlertSummary(result), /拒單|gap_|rejected/)
  assert.deepEqual(page.getUnresolvedUnknownOrders(), [])
  finish(Response.json({ queued: true, etf_basket: true }))
  await submission
})

test('R29 gap recovery accepts only the matching intent or bot and basket, retaining unclear orders', t => {
  const advance = clock(t)
  for (const status of ['queued', 'resting_limit', 'processing']) {
    const ticket = beginOrderSubmission('manual_bot', 'paper_tw', 'batch', 'man', '手動加碼',
      manualBotExpectation(fund, 'BUY'))
    ticket.markUnknown('待核對')
    const a = { ...refill, idempotency_key: ticket.key + '|a', status: 'rejected' }
    const b = { ...a, symbol: 'BBB', quantity: 2, idempotency_key: ticket.key + '|b' }
    const queue = [{ ...refill, status }, { ...refill, status, symbol: 'BBB', quantity: 2, id: 'gap-b' }]
    advance()
    const check = (orders, comps) => reconcilePendingUnknownOrders('paper_tw', orders, [], comps)
    assert.deepEqual(check([a, { ...b, status: 'unknown' }], queue), [])
    assert.deepEqual(check([a, b], [{ ...queue[0], wait_code: 'unknown_reconcile' }]), [])
    const resolved = check([a, b], queue)
    assert.match(formatReconciledAlertSummary(resolved), /已轉自動補買排隊/)
    assert.doesNotMatch(formatReconciledAlertSummary(resolved), /已拒單/)
  }
  const ticket = beginOrderSubmission('manual_bot', 'paper_tw', 'batch', 'man', '手動加碼', manualBotExpectation(fund, 'BUY'))
  ticket.markUnknown('待核對')
  advance()
  const a = { ...refill, idempotency_key: ticket.key + '|a', status: 'rejected' }
  const b = { ...a, symbol: 'BBB', quantity: 2, idempotency_key: ticket.key + '|b' }
  const resolved = reconcilePendingUnknownOrders('paper_tw', [a, b], [], [
    { ...refill, bot_id: 'other' }, { ...refill, etf_basket_id: 'other' },
    { ...refill, intent_id: ticket.key + '-other|gap:AAA' }, { ...refill, status: 'cancelled_user' },
  ])
  assert.deepEqual(resolved[0].confirmedStatuses, ['rejected'])
})

test('R29 only active or executed T+1 shares can complete the same manual sale after reload', async t => {
  const advance = clock(t)
  const ticket = beginOrderSubmission('manual_bot', 'paper_tw', 'sell', 'man', '手動賣出', manualBotExpectation(stock, 'SELL'))
  const page = await import('../src/api.ts?reload-manual-sale')
  const order = { ...sale, idempotency_key: ticket.key }
  const t1 = { ...sale, id: 'next', intent_id: ticket.key + '|t1', status: 'queued' }
  const check = (rows, orders = [order]) => page.reconcilePendingUnknownOrders('paper_tw', orders, [], rows)
  assert.deepEqual(check([t1]), [])
  advance()
  assert.deepEqual(check([]), [])
  for (const patch of [{ bot_id: 'other' }, { symbol: 'other' }, { action: 'BUY' }, { quantity: 999 },
    { quantity: 1001 }, { quantity: 0 }, { quantity: undefined }, { intent_id: ticket.key + '|t10' },
    { intent_id: ticket.key + '-other|t1', id: ticket.key + '|t1' }, { wait_code: 'unknown_reconcile' },
    ...['cancelled_user', 'cancelled', 'expired', 'failed', 'unknown'].map(status => ({ status }))]) {
    assert.deepEqual(check([{ ...t1, ...patch }]), [])
  }
  assert.deepEqual(check([t1], [order, { comp_id: t1.id, status: 'needs_review' }]), [])
  const resolved = check([t1, t1])
  assert.equal(resolved[0].record.key, ticket.key)
  assert.match(formatReconciledAlertSummary(resolved), /已送出.*次一交易日賣出/)
  assert.deepEqual(page.getUnresolvedUnknownOrders(), [])
})

test('R29 a T+1 reservation also matches a derived ID or linked basket, and its order counts only once', t => {
  const advance = clock(t)
  for (const [status, by] of [['executed', 'id'], ['processing', 'basket'], ['resting_limit', 'intent'], ['executed', 'dispatch']]) {
    const ticket = beginOrderSubmission('manual_bot', 'paper_tw', 'sell', 'man', '手動賣出', manualBotExpectation(stock, 'SELL'))
    ticket.markUnknown('待核對')
    advance()
    const key = ticket.key + '|t1'
    const today = { ...sale, idempotency_key: ticket.key, etf_basket_id: 'sell-batch' }
    const orders = by === 'dispatch' ? [today, { ...sale, comp_id: 'next', idempotency_key: key + '|twleg|0' }] : [today]
    const comp = { ...sale, id: 'next', status, ...(by === 'basket' ? { etf_basket_id: 'sell-batch' }
      : by === 'id' ? { id: key + '|0' } : { intent_id: key }) }
    const result = reconcilePendingUnknownOrders('paper_tw', orders, [], [comp])
    assert.equal(result.length, 1)
    assert.match(formatReconciledAlertSummary(result), status === 'executed' ? /隔日預約已執行/ : /次一交易日賣出/)
    assert.deepEqual(getUnresolvedUnknownOrders(), [])
  }
})

test('R30 reload counts 1,000 sold + 100 today + 1,000 deferred once across both sale suffixes and dispatches', async t => {
  const advance = clock(t)
  const tickets = ['today_rem', 'today'].flatMap(suffix => [false, true].map(dispatched => {
    const ticket = beginOrderSubmission('manual_bot', 'paper_tw', suffix + dispatched, 'man', '手動賣出', {
      ...manualBotExpectation({ ...stock, total_shares: 2100 }, 'SELL'), manualAction: 'SELL',
      manualSymbol: stock.symbol, manualBotId: stock.id,
    })
    return { ...ticket, suffix, dispatched }
  }))
  const page = await import('../src/api.ts?reload-r30-split-sale')
  advance()
  for (const { key, suffix, dispatched } of tickets) {
    const first = { ...sale, idempotency_key: key + '|twleg|0' }
    const status = dispatched ? 'executed' : 'queued'
    const odd = { ...sale, id: 'odd', quantity: 100, intent_id: key + '|' + suffix, status }
    const tomorrow = { ...sale, id: 'next', intent_id: key + '|t1', status }
    const oddOrder = { ...sale, quantity: 100, comp_id: 'odd', status: 'filled' }
    const nextOrder = { ...sale, idempotency_key: 'comp:next|twleg|0', status: 'filled' }
    const check = (orders, comps = [tomorrow, odd, odd]) =>
      page.reconcilePendingUnknownOrders('paper_tw', [first, ...orders], [], comps)
    assert.deepEqual(check([], [tomorrow, { ...odd, intent_id: key + '|today_rem_extra' }]), [])
    assert.deepEqual(check([], [tomorrow, { ...odd, quantity: 99 }]), [])
    assert.deepEqual(check([{ ...oddOrder, status: 'unknown' }]), [])
    assert.deepEqual(check([{ ...nextOrder, status: 'needs_review' }]), [])
    assert.deepEqual(check([{ ...nextOrder, comp_id: 'other' }]), [])
    assert.deepEqual(check([{ ...oddOrder, symbol: 'other' }]), [])
    assert.deepEqual(check([{ ...oddOrder, quantity: 99 }]), [])
    const cleared = dispatched && suffix === 'today'
      ? check([{ ...oddOrder, comp_id: 'comp:odd' }, nextOrder], [{ ...odd, quantity: undefined }, tomorrow])
      : check(dispatched ? [oddOrder, nextOrder, nextOrder] : [])
    assert.deepEqual(cleared.map(r => r.record.key), [key])
    const summary = formatReconciledAlertSummary(cleared)
    assert.match(summary, /今日續送/)
    assert.match(summary, dispatched ? /隔日預約已執行/ : /次一交易日賣出/)
    assert.doesNotMatch(summary, /today|t1_|comp:/)
    assert.deepEqual(check([]), [])
  }
  assert.deepEqual(page.getUnresolvedUnknownOrders(), [])
})

test('R30 an executed gap covers one rejected or lost leg, including a dispatch already linked by basket', async t => {
  const advance = clock(t)
  const tickets = ['missing', 'rejected', 'partial-history', 'basket'].map(mode => {
    const plan = manualBotExpectation(fund, 'BUY')
    if (mode === 'basket') plan.etf.basketId = mode
    const ticket = beginOrderSubmission('manual_bot', 'paper_tw', mode, 'man', '手動加碼',
      { ...plan, manualBotId: fund.id, manualAction: 'BUY' })
    return { ...ticket, mode }
  })
  const page = await import('../src/api.ts?reload-r30-gap')
  advance()
  for (const { key, mode } of tickets) {
    const comp = { ...refill, etf_basket_id: mode, intent_id: key + '|gap:AAA', status: 'executed' }
    const a = { ...refill, etf_basket_id: mode, idempotency_key: key + '|0', status: 'rejected' }
    const b = { ...a, symbol: 'BBB', quantity: 2, idempotency_key: key + '|1', status: 'filled' }
    const dispatch = { symbol: 'AAA', action: 'BUY', quantity: 10, status: 'filled', idempotency_key: 'comp:gap',
      etf_basket_id: mode === 'basket' ? mode : undefined }
    const check = (orders, rows = [comp, comp]) => page.reconcilePendingUnknownOrders('paper_tw', orders, [], rows)
    assert.deepEqual(check([b], [{ ...comp, intent_id: key + '|gap:BBB' }]), [])
    assert.deepEqual(check([a, b, { ...dispatch, status: 'unknown' }]), [])
    assert.deepEqual(check([b, { ...dispatch, comp_id: 'gap', status: 'cancel_pending' }]), [])
    const result = check(mode === 'missing' ? [b] : mode === 'partial-history' ?
      [{ ...a, quantity: 4 }, b, dispatch] : [a, b, dispatch])
    assert.deepEqual(result.map(row => row.record.key), [key])
    const summary = formatReconciledAlertSummary(result)
    assert.match(summary, /補買預約已執行/)
    assert.doesNotMatch(summary, /排隊|拒單|gap_|executed/)
  }
  assert.deepEqual(page.getUnresolvedUnknownOrders(), [])
})

test('R31 a gap dispatch uses the same compensation ID with a numeric suffix and verifies all distinct lots together', t => {
  const advance = clock(t)
  for (const suffixes of [['|0'], ['', '|twleg|1'], ['|0', '|1']]) {
    const ticket = beginOrderSubmission('manual_bot', 'paper_tw', 'buy', 'man', '手動加碼', {
      ...manualBotExpectation(fund, 'BUY'), manualBotId: fund.id, manualAction: 'BUY', manualSharesToVerify: 1102,
    })
    ticket.markUnknown('待核對')
    advance()
    const comp = { ...refill, id: 'C1', quantity: 1100, intent_id: ticket.key + '|gap:AAA', status: 'executed' }
    const b = { symbol: 'BBB', quantity: 2, idempotency_key: ticket.key + '|1', status: 'filled' }
    const dispatch = suffixes.map((suffix, i) => ({
      symbol: 'AAA', comp_id: 'C1', idempotency_key: 'comp:C1' + suffix, action: 'BUY',
      quantity: suffixes.length === 1 ? 1100 : i ? 100 : 1000, status: 'submitted',
    }))
    const check = orders => reconcilePendingUnknownOrders('paper_tw', [b, ...orders], [], [comp])
    const [first, ...rest] = dispatch
    assert.deepEqual(check([{ ...first, comp_id: 'C10' }, ...rest]), [])
    assert.deepEqual(check([{ ...first, quantity: first.quantity - 1 }, ...rest]), [])
    assert.deepEqual(check([{ ...first, quantity: first.quantity + 1 }, ...rest]), [])
    if (rest.length) assert.deepEqual(check([first, first]), [])
    const result = check([...rest, first, first])
    assert.deepEqual(result.map(r => r.record.key), [ticket.key])
    assert.match(formatReconciledAlertSummary(result), /補買預約已執行/)
  }
})

test('R31 a requeued gap never masks an unresolved sibling linked by key, compensation or discovered basket', t => {
  const advance = clock(t)
  const ticket = beginOrderSubmission('manual_bot', 'paper_tw', 'buy', 'man', '手動加碼',
    { ...manualBotExpectation(fund, 'BUY'), manualBotId: fund.id, manualAction: 'BUY' })
  ticket.markUnknown('待核對')
  advance()
  const b = { symbol: 'BBB', quantity: 2, idempotency_key: ticket.key + '|1', status: 'filled' }
  const queue = { ...refill, id: 'C1', intent_id: ticket.key + '|gap:AAA' }
  const check = order => reconcilePendingUnknownOrders('paper_tw', [b, order], [], [queue])
  for (const link of [{ idempotency_key: ticket.key }, { idempotency_key: ticket.key + '|0' },
    { idempotency_key: 'comp:C1|0' }, { comp_id: 'C1' }, { etf_basket_id: queue.etf_basket_id }]) {
    for (const status of ['unknown', 'needs_review', 'pending_submit']) {
      assert.deepEqual(check({ ...link, status, symbol: 'AAA', quantity: 10 }), [])
    }
  }
  assert.deepEqual(getUnresolvedUnknownOrders().map(r => r.key), [ticket.key])
  const cleared = check({ ...b, symbol: 'AAA', idempotency_key: ticket.key + '|0', quantity: 10, status: 'rejected' })
  assert.deepEqual(cleared.map(r => r.record.key), [ticket.key])
  assert.match(formatReconciledAlertSummary(cleared), /自動補買排隊/)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R31 an after-hours replay with zero queued shares keeps its key until the triggered basket is accounted for', async t => {
  const advance = clock(t)
  const replay = { etf_basket: true, idempotent_replay: true, basket_id: 'batch', has_pending_gap_intent: true,
    queued: false, queued_shares: 0, queued_comp_ids: [], planned_count: 2, sent_quantity: 0,
    legs: fund.tranches[0].etf_legs.map(leg => ({ symbol: leg.symbol, quantity: leg.planned_shares, status: 'deferred' })) }
  const keys = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    if (keys.length === 1) throw new TypeError('network loss')
    return Response.json(replay)
  })
  const submit = () => submitManualBotOrder(fund, 'BUY', 'paper_tw')
  await submit()
  const { message } = await submit()
  assert.equal(keys[0], keys[1])
  assert.ok(manualReceiptUnknown(replay))
  const [record] = getUnresolvedUnknownOrders()
  assert.equal(record.key, keys[0])
  for (const text of [message, record.reason, manualOrderNotice(replay, fund, 'BUY', 'paper_tw')]) {
    assert.match(text, /已觸發.*下一個可交易時段.*自動補買.*勿重複/)
    assert.doesNotMatch(text, /沒有待送出|已排隊補買|可至.*取消|結果不明/)
  }
  advance()
  const check = rows => reconcilePendingUnknownOrders('paper_tw', [], [], rows)
  const b = { ...refill, symbol: 'BBB', quantity: 2, id: 'gap-b' }
  assert.deepEqual(check([refill, { ...b, etf_basket_id: 'other' }]), [])
  assert.deepEqual(check([refill, b]).map(r => r.record.key), [record.key])
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R31 a prior rejection alone cannot retire an after-hours refill intent before the queue refreshes', async t => {
  const advance = clock(t)
  const legs = [
    { symbol: 'AAA', action: 'BUY', quantity: 10, status: 'rejected' },
    { symbol: 'BBB', action: 'BUY', quantity: 2, status: 'submitted' },
  ]
  t.mock.method(globalThis, 'fetch', async () => Response.json({
    etf_basket: true, idempotent_replay: true, basket_id: 'batch', has_pending_gap_intent: true,
    queued: false, queued_shares: 0, planned_count: 2, legs,
  }))
  const { message } = await submitManualBotOrder(fund, 'BUY', 'paper_tw')
  assert.match(message, /BBB 已送出 2 股.*已觸發.*自動補買/)
  const [record] = getUnresolvedUnknownOrders()
  const orders = legs.map((leg, i) => ({ ...leg, idempotency_key: record.key + '|' + i, etf_basket_id: 'batch' }))
  advance()
  const check = rows => reconcilePendingUnknownOrders('paper_tw', orders, [], rows)
  assert.deepEqual(check([]), [])
  assert.deepEqual(check([{ ...refill, etf_basket_id: 'other' }]), [])
  const result = check([refill])
  assert.deepEqual(result.map(r => r.record.key), [record.key])
  assert.doesNotMatch(formatReconciledAlertSummary(result), /拒單/)
})

test('R29 only confirmed cancellation of this refill announces a permanent stop and refreshes the dashboard immediately', async t => {
  const events = []
  let reply
  t.mock.method(api, 'cancelCompensation', async (id, account) => {
    assert.equal(account, 'paper_tw')
    assert.equal(id, refill.id)
    return reply
  })
  const cancel = () => cancelEtfBotBuy(refill, 'paper_tw', async () => { events.push('refresh') }, s => events.push(s))
  reply = { id: refill.id, status: 'cancelled_user' }
  await cancel()
  assert.match(events[0], /已永久取消此筆補買預約（不會於次一交易日自動重買）/)
  assert.equal(events[1], 'refresh')
  for (reply of [{ id: 'other', status: 'cancelled_user' }, { id: refill.id, status: 'processing' }]) {
    await cancel()
    assert.match(events.at(-2), /尚未確認.*自動更新/)
    assert.doesNotMatch(events.at(-2), /永久取消|processing/)
    assert.equal(events.at(-1), 'refresh')
  }
})

test('R29 replayed reservations use the refreshed status even when stale queue flags and amounts remain', () => {
  for (const status of ['cancelled_user', 'cancelled', 'expired', 'failed', 'executed']) {
    for (const t1_queued_quantity of [0, 1000]) {
      const result = { idempotent_replay: true, queued: true, t1_queued_quantity, order: sale,
        t1_compensation: { quantity: 1000, status, scheduled_open_tw: '週五 09:00' } }
      const text = manualOrderNotice(result, stock, 'SELL', 'paper_tw')
      assert.match(text, /今日已送出 1,000 股/)
      assert.match(text, status === 'executed' ? /隔日預約已執行/ : /原隔日預約已取消/)
      assert.doesNotMatch(text, /排入|預約賣出|可至預約清單取消|09:00|等待成交.*排隊|每日續掛/)
      assert.equal(manualReceiptUnknown({ ...result, queued: false }, { manualSharesToVerify: 2000 }), false)
    }
  }
  for (const status of ['queued', 'processing', 'resting_limit', undefined, 'unknown']) {
    const result = { idempotent_replay: true, order: sale, t1_queued_quantity: status ? 0 : 1000,
      t1_compensation: { quantity: 1000, status } }
    const text = manualOrderNotice(result, stock, 'SELL', 'paper_tw')
    if (status === 'unknown') assert.doesNotMatch(text, /已排入|預計於|unknown/)
    else {
      assert.match(text, /已排入次一交易日/)
      assert.equal(text.match(/次一交易日/g)?.length, 1)
    }
  }
})
