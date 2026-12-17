import assert from 'node:assert/strict'
import { test } from 'node:test'
import { mockStorage } from './mockStorage.ts'
import { manualBotExpectation, manualReceiptExpectation, manualReceiptUnknown, submitManualBotOrder } from '../src/utils/manualBotOrder.ts'
import { submitEtfOrder } from '../src/utils/etfSubmission.ts'
import { api, getUnresolvedUnknownOrders as pending, reconcilePendingUnknownOrders as reconcile } from '../src/api.ts'

const basket = { id: 'basket', ticker: 'TEST', constituents: [{ symbol: 'AAA' }, { symbol: 'BBB' }] }
const buy = { action: 'BUY', budget_usd: 500, tif: 'DAY', slippage_limit_pct: 0.5 } as const

const stalePreview = {
  executable_legs_count: 1,
  legs: [
    { symbol: 'AAA', action: 'BUY', current_price: 70, planned_shares: 1 },
    { symbol: 'BBB', action: 'BUY', current_price: 101, planned_shares: 0 },
  ],
}
const unknown400 = (body: object) => Response.json(body, { status: 400, headers: { 'X-Order-Outcome': 'unknown' } })
const deferredBasket = {
  etf_id: basket.id, etf_basket_id: 'server-basket', planned_count: 2, unknown: true, unknown_count: 1,
  queued_count: 0, skipped_count: 1, detail: '結果不明', aborted_reason: 'unknown_order',
  legs: [
    { symbol: 'AAA', status: 'unknown', quantity: 1, order: { idempotency_key: 'server-child-A' } },
    { symbol: 'BBB', status: 'skipped_unknown_order', quantity: 1, limit_price: 95 },
  ],
}

test('R23-P1-14 HTTP 400 retains the actual two-leg plan, basket ID and child key through a later timeout', async t => {
  mockStorage(t)
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    const key = init.headers['X-Idempotency-Key']
    keys.push(key)
    if (keys.length > 2) throw new DOMException('timeout', 'AbortError')
    return unknown400({ ...deferredBasket, idempotency_key: key })
  })
  await assert.rejects(api.tradeCustomETF(basket.id, buy, 'paper', 'key'), error => {
    assert.equal(error.orderOutcome, 'unknown')
    assert.deepEqual(error.payload, { ...deferredBasket, idempotency_key: 'key' })
    return true
  })
  const submit = () => submitEtfOrder(basket, { ...buy, budget_usd: 200 }, 'paper', { current: null }, undefined, stalePreview)
  const { receipt, message } = await submit()
  assert.ok(receipt?.unknown && receipt.resumable)
  assert.match(message, /結果不明.*續送/)
  const [original] = pending()
  assert.equal(original.etf?.expectedMinChildren, 2)
  assert.equal(original.etf?.basketId, 'server-basket')
  assert.equal(original.etf?.unverifiedPlan, false)
  await submit()
  assert.deepEqual(keys, ['key', original.key, original.key])
  assert.deepEqual(pending()[0].etf, original.etf)
  t.mock.method(Date, 'now', () => original.createdAt + 16_000)
  const a = { idempotency_key: 'server-child-A', symbol: 'AAA', status: 'submitted', etf_basket_id: 'server-basket' }
  const b = { ...a, idempotency_key: original.key + '|1', symbol: 'BBB' }
  assert.deepEqual(reconcile('paper', [a]), [])
  assert.deepEqual(reconcile('paper', [a, { ...b, etf_basket_id: 'other' }]), [])
  assert.deepEqual(reconcile('paper', [{ ...a, idempotency_key: original.key + '|0' }, b]), [])
  assert.equal(reconcile('paper', [a, b]).length, 1)
  assert.deepEqual(pending(), [])
})

test('R23-P1-14 timeout or plain 400 requires every executable symbol, or all constituents without a preview', async t => {
  mockStorage(t)
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  const replies = [
    () => new Response('gateway timeout', { status: 504 }),
    () => new Response('委託結果不明', { status: 400 }),
    () => { throw new DOMException('timeout', 'AbortError') },
  ]
  t.mock.method(globalThis, 'fetch', async () => replies.shift()!())
  while (replies.length) {
    const preview = replies.length === 3 ? undefined : {
      executable_legs_count: 2, legs: stalePreview.legs.map(leg => ({ ...leg, planned_shares: 1 })),
    }
    const { message } = await submitEtfOrder(basket, buy, 'paper', { current: null }, undefined, preview)
    assert.match(message, /結果不明.*切勿重複送單/)
    const [record] = pending()
    assert.equal(record.etf?.unverifiedPlan, true)
    assert.equal(record.etf?.expectedMinChildren, 2)
    const a = { idempotency_key: record.key + '|0', status: 'filled', symbol: 'AAA' }
    const b = { ...a, idempotency_key: record.key + '|1', symbol: 'BBB' }
    now += 60_000
    assert.deepEqual(reconcile('paper', [a]), [])
    const clear = { id: basket.id, has_pending_resume: false, has_unclear_orders: false, queued_comps_count: 0 }
    assert.deepEqual(reconcile('paper', [a, { ...b, symbol: 'AAA' }], [clear]), [])
    assert.deepEqual(reconcile('paper', [a, { ...b, status: 'unknown' }], [clear]), [])
    assert.deepEqual(reconcile('paper', [b, a]), [])
    assert.equal(reconcile('paper', [b, a], [clear]).length, 1)
    assert.deepEqual(pending(), [])
  }
})

test('R23-P1-14 a count-only HTTP 400 expands the plan and a verified replay supersedes a tentative plan', async t => {
  mockStorage(t)
  const replies = [
    unknown400({ planned_count: 3, detail: '核對中' }),
    new Response('', { status: 504 }),
    Response.json({ idempotent_replay: true, planned_count: 1, legs: [{ symbol: 'AAA', status: 'filled', quantity: 1 }] }),
  ]
  t.mock.method(globalThis, 'fetch', async () => replies.shift())
  const submit = () => submitEtfOrder(basket, buy, 'paper', { current: null }, undefined, stalePreview)
  assert.ok((await submit()).receipt?.unknown)
  const [record] = pending()
  assert.equal(record.etf?.expectedMinChildren, 3)
  t.mock.method(Date, 'now', () => record.createdAt + 16_000)
  const orders = ['AAA', 'BBB', 'CCC'].map((symbol, i) => ({
    idempotency_key: record.key + '|' + i, symbol, status: 'submitted',
  }))
  assert.deepEqual(reconcile('paper', orders.slice(0, 2)), [])
  assert.equal(reconcile('paper', orders).length, 1)
  await submit()
  assert.ok(pending()[0].etf?.unverifiedPlan)
  assert.equal((await submit()).receipt?.unknown, false)
  assert.deepEqual(pending(), [])
})

test('R23-P2-03 retirement supersedes stale Unknown, scheduled and deferred fields while keeping prior fills', async t => {
  mockStorage(t)
  const first = { symbol: 'AAA', status: 'filled', quantity: 2 }
  const cancelled = { symbol: 'BBB', status: 'cancelled', quantity: 1 }
  let replay
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    if (!replay) return unknown400(deferredBasket)
    assert.equal(init.headers['X-Idempotency-Key'], pending()[0].key)
    return Response.json({
      ...deferredBasket, idempotent_replay: true, queued: true, queued_count: 1,
      message: '確認後自動續送', aborted_reason: 'resume_pending',
      legs: [first, deferredBasket.legs[1]], ...replay,
    })
  })
  for (const terminal of [
    { cancelled: true }, { resumable: false }, { event: 'custom_etf_cancelled' }, { legs: [first, cancelled] },
    { cancelled: true, resumable: false, event: 'custom_etf_cancelled', queued_count: 0, skipped_count: 0, legs: [first, cancelled] },
  ]) {
    replay = undefined
    const ref = { current: null }
    const submit = () => submitEtfOrder(basket, buy, 'paper', ref)
    assert.ok((await submit()).receipt?.unknown)
    replay = terminal
    const { receipt, message } = await submit()
    assert.ok(receipt?.cancelled && receipt.replay)
    assert.equal(receipt.unknown, false)
    assert.equal(receipt.resumable, false)
    assert.equal(receipt.pending, false)
    assert.match(receipt.rows[1].text, /已取消/)
    assert.match(message, /已取消續送.*已成交 2 股/)
    assert.doesNotMatch(message, /結果不明|尚未送出|待確認|自動續送|已預約|自動送出/)
    assert.equal(ref.current, null)
    assert.deepEqual(pending(), [])
  }
})

test('R23-P2-03 a terminal snapshot must identify the same parent, including on an HTTP error replay', async t => {
  mockStorage(t)
  const terminal = { event: 'custom_etf_cancelled', idempotent_replay: true, etf_id: basket.id }
  const replies = [
    unknown400(deferredBasket),
    Response.json({ ...terminal, etf_basket_id: 'other' }),
    Response.json({ ...terminal, etf_basket_id: 'server-basket' }, { status: 400 }),
  ]
  t.mock.method(globalThis, 'fetch', async () => replies.shift())
  const ref = { current: null }
  const submit = () => submitEtfOrder(basket, buy, 'paper', ref)
  await submit()
  const [record] = pending()
  assert.match((await submit()).message, /回執與原委託不符/)
  for (const state of [
    terminal, { ...terminal, idempotency_key: 'another-key' },
    { ...terminal, idempotency_key: record.key, etf_id: 'other' },
    { ...terminal, idempotency_key: record.key, etf_basket_id: 'another-basket' },
    { idempotency_key: record.key, legs: [{ symbol: 'BBB', status: 'cancelled' }] },
    { idempotency_key: record.key, legs: [{ symbol: 'AAA', status: 'submitted' },
      { symbol: 'BBB', status: 'cancelled', order: { status: 'cancelled' } }] },
  ]) assert.deepEqual(reconcile('paper', [], [state]), [])
  assert.equal(pending()[0].key, record.key)
  assert.ok((await submit()).receipt?.cancelled)
  assert.deepEqual(pending(), [])
  assert.equal(ref.current, null)
})

test('R23-P2-03 explicit retirement with zero queued orders and emergency SELL settle only the original ETF after refresh', async t => {
  mockStorage(t)
  const clear = { id: basket.id, has_pending_resume: false, has_unclear_orders: false, needs_review_count: 0 }
  const calls: string[] = []
  t.mock.method(globalThis, 'fetch', async (url, init) => {
    if (url.endsWith('/compensations/cancel')) {
      calls.push('cancel')
      return Response.json({ etf_id: basket.id, cancelled: 0, has_pending_resume: false })
    }
    const { action } = JSON.parse(init.body)
    calls.push(action)
    return action === 'BUY' ? unknown400(deferredBasket) : Response.json({
      etf_id: basket.id, planned_count: 1, legs: [{ symbol: 'AAA', status: 'submitted', quantity: 1 }],
    })
  })
  for (const action of ['cancel', 'SELL']) {
    await submitEtfOrder(basket, buy, 'paper', { current: null })
    const [record] = pending()
    assert.deepEqual(reconcile('paper', [], [clear]), [])
    if (action === 'cancel') {
      await api.cancelCustomETFCompensations(basket.id, 'paper', true)
    } else {
      await submitEtfOrder({ ...basket, has_pending_resume: true },
        { action: 'SELL', sell_ratio_pct: 100 }, 'paper', { current: null })
    }
    assert.deepEqual(reconcile('paper_tw', [], [clear]), [])
    for (const state of [{ id: basket.id }, { ...clear, id: 'other' }, { ...clear, has_pending_resume: true },
      { ...clear, has_unclear_orders: true }, { ...clear, needs_review_count: 1 }]) {
      assert.deepEqual(reconcile('paper', [], [state]), [])
    }
    assert.equal(reconcile('paper', [], [clear])[0].record.key, record.key)
    assert.deepEqual(pending(), [])
  }
  assert.deepEqual(calls, ['BUY', 'cancel', 'BUY', 'SELL'])
})

test('R23-P1-15 a final manual Unknown overrides an earlier Submitted event without losing the key', async t => {
  mockStorage(t)
  const bot = { id: 'bot', symbol: 'AAA', tranches: [], total_shares: 1 }
  const submitted = { status: 'submitted', symbol: 'AAA', quantity: 1 }
  const keys: string[] = []
  const replies = [
    Response.json({ event: 'order_unknown', order: submitted, message: '已送出，等待成交' }),
    Response.json({ event: 'order_submitted', unknown: true, order: submitted }),
    Response.json({ event: 'order_submitted', order: { ...submitted, status: 'needs_review' } }),
    unknown400({ detail: '已送出', order: submitted }),
    Response.json({ event: 'order_unknown', detail: '請核對' }, { status: 400 }),
  ]
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return replies.shift()
  })
  while (replies.length) {
    const { result, message } = await submitManualBotOrder(bot, 'BUY', 'paper')
    assert.equal(result, undefined)
    assert.match(message, /委託結果不明.*切勿重複送單/)
    assert.doesNotMatch(message, /已送出|等待成交|下單失敗/)
    assert.deepEqual(pending().map(row => row.key), [keys[0]])
  }
  const [record] = pending()
  t.mock.method(Date, 'now', () => record.createdAt + 16_000)
  const order = { ...submitted, idempotency_key: record.key }
  assert.deepEqual(reconcile('paper', [{ ...order, status: 'needs_review' }]), [])
  assert.equal(reconcile('paper', [order]).length, 1)
  assert.equal(new Set(keys).size, 1)
})

test('R23-P1-14 manual ETF HTTP 400 also uses server-reported siblings and child identities', async t => {
  mockStorage(t)
  const bot = {
    id: 'bot', symbol: 'TEST', custom_etf_id: basket.id, total_shares: 0, tranches: [],
    etf_constituents: [{ symbol: 'AAA', target_weight_pct: 100 }],
  }
  t.mock.method(globalThis, 'fetch', async () => unknown400(deferredBasket))
  const { message } = await submitManualBotOrder(bot, 'BUY', 'paper', { budget_usd: 200 })
  assert.match(message, /結果不明/)
  const [record] = pending()
  assert.equal(record.etf?.expectedMinChildren, 2)
  assert.equal(record.manualSharesToVerify, 2)
  t.mock.method(Date, 'now', () => record.createdAt + 16_000)
  const a = { symbol: 'AAA', quantity: 1, idempotency_key: 'server-child-A', status: 'filled' }
  const b = { ...a, symbol: 'BBB', idempotency_key: record.key + '|1' }
  assert.deepEqual(reconcile('paper', [a]), [])
  assert.equal(reconcile('paper', [a, b]).length, 1)
})

test('R22-P1-07 deferred ETF legs survive the grace period and incomplete same-key replays until both orders arrive', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders: pending, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  const keys: string[] = []
  const first = { symbol: 'AAA', status: 'submitted', quantity: 3 }
  const second = { symbol: 'BBB', status: 'filled', quantity: 2 }
  let status = 'skipped_unknown_order'
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    const key = init.headers['X-Idempotency-Key']
    keys.push(key)
    const unknown = keys.length === 1
    return Response.json({
      idempotent_replay: !unknown, planned_count: status ? 2 : undefined,
      unknown, unknown_count: Number(unknown), skipped_count: status ? 1 : 0,
      aborted_reason: status.replace('skipped_', ''),
      legs: [
        { ...first, status: unknown ? 'unknown' : 'submitted', order: { idempotency_key: key + '|etf|AAA|BUY' } },
        ...(status ? [{ ...second, status }] : []),
      ],
    })
  })
  const ref = { current: null }
  const submit = () => submitEtfOrder(basket, buy, 'paper', ref)
  const initial = await submit()
  assert.ok(initial.receipt?.unknown)
  assert.match(initial.message, /自動核對.*續送.*解除警示/)
  const [original] = pending()
  assert.equal(original.etf?.expectedMinChildren, 2)
  const a = { ...first, idempotency_key: original.key + '|etf|AAA|BUY' }
  const b = { ...second, idempotency_key: original.key + '|etf|BBB|BUY' }
  now += 16_000
  assert.deepEqual(reconcile('paper', [a]), [])
  assert.equal(pending()[0].key, original.key)
  for (status of ['skipped_unknown_order', 'skipped_broker_unhealthy', 'skipped_insufficient_cash',
    'skipped_cash_shortfall', 'skipped_cash_mismatch', 'skipped_balance_unavailable',
    'skipped_resume_pending', 'skipped_unattempted', 'skipped_future_condition', '']) {
    assert.ok((await submit()).receipt?.unknown, status)
    now += 16_000
    assert.equal(ref.current?.key, original.key)
    assert.equal(pending()[0].etf?.expectedMinChildren, 2)
    assert.deepEqual(reconcile('paper', [a, a]), [])
    assert.deepEqual(reconcile('paper', [a, { ...b, status: 'needs_review' }]), [])
    assert.deepEqual(reconcile('paper', [a, { ...b, status: 'cancel_pending' }]), [])
    assert.deepEqual(reconcile('paper', [a, { ...b, symbol: 'AAA' }]), [])
  }
  assert.deepEqual([...new Set(keys)], [original.key])
  assert.equal(reconcile('paper', [b, a]).length, 1)
  assert.deepEqual(pending(), [])
})

test('R22-P1-07 permanent exclusions alone reduce the count, aggregate skipped_count cannot hide deferred orders', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders: pending, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const full = { ...basket, constituents: [...basket.constituents, { symbol: 'CCC' }, { symbol: 'DDD' }] }
  t.mock.method(globalThis, 'fetch', async () => Response.json({
    planned_count: 4, unknown: true, unknown_count: 1, skipped_count: 3, aborted_reason: 'unknown_order',
    legs: [
      { symbol: 'AAA', status: 'unknown', quantity: 5 },
      { symbol: 'CCC', status: 'skipped_zero_shares', quantity: 0 },
      { symbol: 'DDD', status: 'skipped_already_at_target', quantity: 0 },
    ],
  }))
  await submitEtfOrder(full, buy, 'paper', { current: null })
  const [record] = pending()
  assert.equal(record.etf?.expectedMinChildren, 2)
  assert.deepEqual(record.etf?.children.map(c => c.symbol), ['AAA', 'BBB'])
  t.mock.method(Date, 'now', () => record.createdAt + 60_000)
  const a = { symbol: 'AAA', idempotency_key: record.key + '|0', status: 'filled' }
  assert.deepEqual(reconcile('paper', [a]), [])
  assert.equal(reconcile('paper', [a, { ...a, symbol: 'BBB', idempotency_key: record.key + '|1' }]).length, 1)
})

test('R22-P1-07 a confirmed parent abort or cancellation settles a same-key replay', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders: pending } = await import('../src/api.ts')
  let abort = ''
  const calls: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    calls.push(init.headers['X-Idempotency-Key'])
    return Response.json({
      planned_count: 2, unknown: false, unknown_count: 0,
      idempotent_replay: Boolean(abort), aborted_reason: abort || 'broker_unhealthy', skipped_count: 1,
      legs: [{ symbol: 'AAA', status: 'filled', quantity: 3 },
        { symbol: 'BBB', status: 'skipped_' + (abort || 'broker_unhealthy'), quantity: 2 }],
    })
  })
  for (const final of ['kill_switch', 'cancelled', 'aborted']) {
    abort = ''
    const ref = { current: null }
    assert.ok((await submitEtfOrder(basket, buy, 'paper', ref)).receipt?.unknown)
    assert.equal(pending().length, 1)
    abort = final
    assert.equal((await submitEtfOrder(basket, buy, 'paper', ref)).receipt?.unknown, false)
    assert.equal(calls.at(-1), calls.at(-2))
    assert.equal(ref.current, null)
    assert.deepEqual(pending(), [])
  }
})

test('R22-P2-05 an unresolved key survives multiple days, storage writes and timeouts until proof or explicit dismissal', async t => {
  mockStorage(t)
  const { beginOrderSubmission } = await import('../src/utils/orderSubmissionGuard.ts')
  const { dismissUnknownOrderAlerts, getUnresolvedUnknownOrders: pending,
    reconcileUnknownOrderAlertsWithOrders: reconcile, unknownOrderLabel } = await import('../src/api.ts')
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  const order = () => beginOrderSubmission('spot', 'paper_tw', 'same', 'spot', '買進 TEST', { spotSharesToVerify: 1200 })
  const original = order()
  original.markUnknown('回應逾時')
  const [before] = pending()
  assert.doesNotMatch(unknownOrderLabel(before), /超過/)
  now += 3 * 86400_000
  beginOrderSubmission('bot', 'paper', 'other', 'bot', '建立機器人')
  assert.match(unknownOrderLabel(pending()[0]), /超過 24 小時.*核對/)
  const retry = order()
  assert.equal(retry.key, original.key)
  retry.fail(new Error('timeout'), '尚未核對')
  assert.equal(pending()[0].createdAt, before.createdAt)
  const a = { idempotency_key: original.key + '|0', status: 'filled', quantity: 1000 }
  const b = { ...a, idempotency_key: original.key + '|1', quantity: 200 }
  assert.deepEqual(reconcile('paper_tw', [a]), [])
  assert.equal(order().key, original.key)
  assert.equal(reconcile('paper_tw', [a, b]).length, 1)
  const next = order()
  assert.notEqual(next.key, original.key)
  next.markUnknown('核對中')
  now += 5 * 86400_000
  assert.equal(order().key, next.key)
  dismissUnknownOrderAlerts()
  assert.notEqual(order().key, next.key)
})

test('D09-P2-1 manual bot TW split orders require the full requested quantity after a timeout', async t => {
  mockStorage(t)
  const { beginOrderSubmission } = await import('../src/utils/orderSubmissionGuard.ts')
  const { getUnresolvedUnknownOrders: pending, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const bot = { total_shares: 1200, tranches: [{ status: 'waiting', planned_shares: 1500, filled_shares: 300 }] }
  const plan = manualBotExpectation(bot, 'BUY')
  assert.deepEqual(plan, manualBotExpectation(bot, 'SELL'))
  assert.equal(plan.manualSharesToVerify, 1200)
  const submission = beginOrderSubmission('manual_bot', 'paper_tw', 'manual', 'man', '手動加碼', plan)
  submission.fail(new Error('timeout'), '結果不明')
  const [record] = pending()
  t.mock.method(Date, 'now', () => record.createdAt + 16_000)
  const a = { idempotency_key: submission.key + '|twleg|0', status: 'filled', quantity: 1000 }
  const b = { ...a, idempotency_key: submission.key + '|twleg|1', status: 'submitted', quantity: 200 }
  for (const orders of [[a], [a, a], [a, { ...b, status: 'unknown' }], [a, { ...b, quantity: 199 }]]) {
    assert.deepEqual(reconcile('paper_tw', orders), [])
    assert.equal(pending()[0].key, submission.key)
    assert.ok(manualReceiptUnknown({ split_orders: orders.slice(0, 1) }, plan))
  }
  assert.ok(!manualReceiptUnknown({ split_orders: [a, b] }, plan))
  assert.equal(reconcile('paper_tw', [a, b]).length, 1)
  assert.deepEqual(pending(), [])
})

test('D09-P2-1 manual ETF bot order checks all symbols and shares, including split children and size-based plans', async t => {
  mockStorage(t)
  const { beginOrderSubmission } = await import('../src/utils/orderSubmissionGuard.ts')
  const { getUnresolvedUnknownOrders: pending, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const bot = {
    custom_etf_id: 'basket', total_shares: 1300,
    etf_constituents: [{ symbol: 'AAA', shares: 1200, target_weight_pct: 70 }, { symbol: 'BBB', shares: 100, target_weight_pct: 30 }],
    tranches: [{ status: 'waiting', planned_shares: 1400, filled_shares: 100, etf_legs: [
      { symbol: 'AAA', planned_shares: 1300, filled_shares: 100 }, { symbol: 'BBB', planned_shares: 100, filled_shares: 0 },
    ] }],
  }
  const plan = manualBotExpectation(bot, 'BUY')
  assert.deepEqual(plan, manualBotExpectation(bot, 'SELL'))
  assert.equal(plan.etf?.expectedMinChildren, 2)
  const extra = manualBotExpectation(bot, 'BUY', { budget_usd: 50000 })
  assert.equal(extra.etf?.expectedMinChildren, 2)
  const legs = [{ symbol: 'AAA', quantity: 1200, status: 'unknown' }, { symbol: 'BBB', quantity: 100, status: 'deferred' }]
  assert.deepEqual(manualReceiptExpectation(extra, { legs }), plan)
  assert.deepEqual(manualReceiptExpectation(plan, { legs: [legs[0]], idempotent_replay: true }), plan)
  const submission = beginOrderSubmission('manual_bot', 'paper_tw', 'basket', 'man', '手動加碼', plan)
  submission.markUnknown('結果不明')
  const [record] = pending()
  t.mock.method(Date, 'now', () => record.createdAt + 16_000)
  const a = { idempotency_key: record.key + '|AAA|0', symbol: 'AAA', status: 'submitted', quantity: 1000 }
  const odd = { ...a, idempotency_key: record.key + '|AAA|1', quantity: 200 }
  const b = { ...a, idempotency_key: record.key + '|BBB|0', symbol: 'BBB', quantity: 100 }
  for (const rows of [[a], [a, b], [a, odd, { ...b, symbol: 'AAA' }]]) {
    assert.deepEqual(reconcile('paper_tw', rows), [])
  }
  assert.equal(reconcile('paper_tw', [a, odd, b]).length, 1)
  assert.deepEqual(pending(), [])
})
