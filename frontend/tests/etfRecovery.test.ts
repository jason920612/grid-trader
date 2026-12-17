import assert from 'node:assert/strict'
import { test } from 'node:test'
import { api, getUnresolvedUnknownOrders as pending, reconcilePendingUnknownOrders as reconcile } from '../src/api.ts'
import { etfReceipt } from '../src/utils/etfReceipt.ts'
import { submitEtfOrder } from '../src/utils/etfSubmission.ts'
import { etfCancelOutcome } from '../src/utils/etfTradeControls.ts'
import { etfQueuePlan } from '../src/utils/etfTif.ts'
import { mockStorage } from './mockStorage.ts'

const etf = { id: 'etf-test', ticker: 'TEST', constituents: [{ symbol: 'AAA' }, { symbol: 'BBB' }] }
const rebalance = { action: 'REBALANCE', tif: 'DAY', slippage_limit_pct: 0 }
const preview = {
  executable_legs_count: 1, legs: [
    { symbol: 'AAA', action: 'SELL', planned_shares: 1, current_price: 40 },
    { symbol: 'BBB', action: 'HOLD', planned_shares: 0, current_price: 60 },
  ],
}
const clear = { id: etf.id, has_pending_resume: false, has_unclear_orders: false, queued_comps_count: 0 }
const first = { symbol: 'AAA', action: 'SELL', quantity: 1, status: 'submitted' }
const second = { symbol: 'BBB', action: 'BUY', quantity: 1, status: 'filled' }
const live = { etf_id: etf.id, planned_count: 2, legs: [first, second] }

test('R24-P1-16 a HOLD is optional but actual additional orders still require a clean live snapshot', async t => {
  mockStorage(t)
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  let reply
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return reply()
  })
  for (reply of [
    () => { throw new TypeError('network loss') }, () => new Response(''), () => new Response('', { status: 400 }),
    () => new Response(null, { status: 204 }), () => Response.json({}), () => Response.json({ legs: [] }),
  ]) {
    const submit = () => submitEtfOrder(etf, rebalance, 'paper', { current: null }, undefined, preview)
    await submit()
    const [record] = pending()
    assert.ok(record.etf.unverifiedPlan)
    assert.deepEqual(record.etf.children.map(c => c.symbol), ['AAA'])
    const a = { ...first, idempotency_key: record.key + '|etf|AAA|SELL', bot_id: etf.id }
    const b = { ...second, idempotency_key: record.key + '|etf|BBB|BUY', custom_etf_id: etf.id }
    now += 60_000
    assert.deepEqual(reconcile('paper', [a]), [])
    assert.deepEqual(reconcile('paper', [{ ...a, has_pending_resume: true }], [clear]), [])
    assert.deepEqual(reconcile('paper', [a, b]), [])
    for (const state of [{ id: etf.id }, { ...clear, id: 'other' }, { ...clear, intent_id: record.key, has_pending_resume: true },
      { ...clear, has_unclear_orders: true }, { ...clear, needs_review_count: 1 },
      { ...clear, open_orders_count: 2 }]) {
      assert.deepEqual(reconcile('paper', [a, b], [state]), [])
    }
    for (const comp of [{ symbol: 'BBB', bot_id: etf.id, status: 'queued' },
      { symbol: 'BBB', source: 'custom_etf', status: 'queued' },
      { symbol: 'BBB', custom_etf_id: etf.id, status: 'processing' },
      { idempotency_key: record.key + '|etf|BBB|BUY', status: 'needs_review' }]) {
      assert.deepEqual(reconcile('paper', [a, b], [clear], [{ ...comp, intent_id: record.key + '|leg:1' }]), [])
    }
    assert.deepEqual(reconcile('paper', [a, { ...b, custom_etf_id: 'wrong' }], [clear]), [])
    assert.deepEqual(reconcile('paper', [a, { ...b, idempotency_key: record.key + '|other', status: 'unknown' }], [clear]), [])
    assert.deepEqual(reconcile('paper', [], [clear]), [])
    await submit()
    assert.equal(keys.at(-1), record.key)
    assert.equal(pending()[0].createdAt, record.createdAt)
    assert.equal(reconcile('paper', [a, b], [{ ...clear, has_pending_resume: true, open_orders_count: 1, queued_comps_count: 1 }],
      [{ bot_id: 'other', symbol: 'AAA', status: 'queued' }]).length, 1)
    assert.deepEqual(pending(), [])
  }
})

test('R24-P2-06 a one-leg server plan replaces a tentative TW split on execution, replay and reconciliation', async t => {
  mockStorage(t)
  const tw = { ...etf, constituents: [{ symbol: 'AAA' }] }
  const split = { executable_legs_count: 1, legs: [
    { ...first, current_price: 40, planned_shares: 1200, tw_legs: [{ quantity: 1000 }, { quantity: 200 }] },
  ] }
  const payload = { action: 'SELL', tif: 'ROD', sell_ratio_pct: 100 }
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  const actual = { ...first, quantity: 1000, status: 'unknown', order: { idempotency_key: 'only-lot' } }
  const one = { etf_id: tw.id, planned_count: 1, unknown_count: 1, unknown: true, legs: [actual] }
  let response
  t.mock.method(globalThis, 'fetch', async () => {
    if (!response) throw new Error('network loss')
    return Response.json(response, { status: 400 })
  })
  const submit = () => submitEtfOrder(tw, payload, 'paper_tw', { current: null }, undefined, split)
  for (const source of ['execution', 'replay', 'reconcile', 'count-only']) {
    response = undefined
    if (source !== 'execution') {
      await submit()
      assert.equal(pending()[0].etf.plannedCount, 2)
    }
    if (source === 'reconcile' || source === 'count-only') {
      const [record] = pending()
      assert.deepEqual(reconcile('paper_tw', [], [{ ...one, idempotency_key: 'wrong' }]), [])
      assert.equal(pending()[0].etf.plannedCount, 2)
      const proof = source === 'count-only' ? { planned_count: 1 } : one
      assert.deepEqual(reconcile('paper_tw', [], [{ ...proof, idempotency_key: record.key }]), [])
    } else {
      response = { ...one, idempotent_replay: source === 'replay' }
      const { receipt } = await submit()
      assert.match(receipt.summary, /共 1 筆/)
    }
    const [record] = pending()
    assert.equal(record.etf.plannedCount, 1)
    assert.equal(record.etf.expectedMinChildren, 1)
    assert.equal(record.etf.children.length, 1)
    assert.equal(record.etf.unverifiedPlan, false)
    now += 20_000
    const child = { ...first, idempotency_key: record.key + '|0' }
    if (source === 'count-only') {
      assert.deepEqual(reconcile('paper_tw', [{ ...child, symbol: 'BBB' }]), [])
      assert.equal(reconcile('paper_tw', [child]).length, 1)
    } else {
      assert.deepEqual(reconcile('paper_tw', [child]), [])
      assert.deepEqual(reconcile('paper_tw', [{ ...first, ...actual.order }]), [])
      assert.equal(reconcile('paper_tw', [{ ...first, ...actual.order, quantity: actual.quantity }]).length, 1)
    }
    assert.deepEqual(pending(), [])
  }
})

const queued = { symbol: 'CCC', action: 'SELL', quantity: 1, compensation_id: 'c', status: 'queued' }
const comp = { id: 'c', symbol: 'CCC', action: 'SELL', status: 'queued', quantity: 1, bot_id: etf.id }
const cancelled = { ...second, status: 'cancelled' }
const retired = { ...live, cancelled: true, resumable: false, event: 'custom_etf_cancelled',
  queued_count: 0, unknown_count: 0, unknown: false, aborted_reason: 'rebalance_sell_failed' }

test('R24-P1-18 a cancelled parent cannot hide a live seller or an uncertain child, including compensation-only replies', () => {
  for (const status of ['unknown', 'Unknown', 'needs_review', 'pending_submit']) {
    const order = { ...first, status }
    for (const data of [
      { legs: [order, queued, cancelled] },
      { legs: [{ ...first, order }, queued, cancelled], compensations: [comp] },
      { legs: [{ ...first, order }, cancelled], compensations: [comp] },
      { legs: [cancelled], compensations: [comp, { ...order, id: 'a' }] },
      { legs: [order, { ...queued, status: 'cancelled', compensation_status: 'queued' }, cancelled] },
    ]) {
      const receipt = etfReceipt({ ...retired, planned_count: 3, ...data }, 'paper')
      assert.ok(receipt.warning && receipt.pending && receipt.unknown && receipt.requiresReconciliation)
      assert.equal(receipt.cancelled, false)
      assert.equal(receipt.queued, 1)
      assert.equal(receipt.unknownCount, 1)
      assert.match(receipt.summary, /部分已取消.*已預約 1 筆.*待確認 1 筆/)
      assert.match(receipt.guidance, /仍有預約.*自動送出.*自動核對.*勿重複下單/)
      assert.doesNotMatch(receipt.guidance, /不會再送出|已中止/)
      assert.equal(receipt.rows.find(r => r.leg.symbol === 'CCC').text, '已預約開盤')
      assert.match(receipt.rows.find(r => r.leg.symbol === 'AAA').text, /待核對|送單中/)
    }
  }
})

test('R24-P1-18 mixed cancellation keeps the original key until remaining queue and review both resolve', async t => {
  mockStorage(t)
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  const replies = [
    { ...retired, legs: [{ ...first, status: 'needs_review' }, cancelled] },
    { ...retired, legs: [first, queued, cancelled], planned_count: 3, compensations: [comp] },
    { ...retired, legs: [first, { ...queued, status: 'cancelled' }, cancelled], planned_count: 3 },
  ]
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return Response.json(replies.shift())
  })
  const ref = { current: null }
  const submit = () => submitEtfOrder(etf, rebalance, 'paper', ref, undefined, preview)
  assert.ok((await submit()).receipt.unknown)
  const [record] = pending()
  now += 20_000
  const a = { ...first, idempotency_key: record.key + '|0' }
  assert.deepEqual(reconcile('paper', [a], [{ ...replies[0], idempotency_key: record.key }]), [])
  const { receipt, message } = await submit()
  assert.match(message, /仍有預約/)
  assert.equal(receipt.unknown, false)
  assert.ok(receipt.requiresReconciliation)
  assert.equal(pending()[0].key, record.key)
  assert.equal(ref.current.key, record.key)
  assert.deepEqual(reconcile('paper', [a], [clear], [comp]), [])
  assert.deepEqual(reconcile('paper', [a], [clear]), [])
  assert.ok((await submit()).receipt.cancelled)
  assert.deepEqual(pending(), [])
  assert.equal(ref.current, null)
  assert.equal(new Set(keys).size, 1)
})

test('R24-P1-18 a queued seller clears automatically only after the same basket has a confirmed live order', async t => {
  mockStorage(t)
  const basketId = 'server-basket'
  const a = { ...first, idempotency_key: 'comp:a', etf_basket_id: basketId, bot_id: etf.id, status: 'cancelled' }
  const c = { ...queued, idempotency_key: 'comp:c', etf_basket_id: basketId, bot_id: etf.id, status: 'submitted' }
  t.mock.method(globalThis, 'fetch', async () => Response.json({
    ...retired, etf_basket_id: basketId, planned_count: 3, legs: [{ ...a, order: a }, queued, cancelled],
    compensations: [comp], queued_count: 1,
  }))
  const { receipt } = await submitEtfOrder(etf, rebalance, 'paper', { current: null }, undefined, preview)
  assert.ok(receipt.requiresReconciliation && receipt.pending && !receipt.cancelled)
  const [record] = pending()
  t.mock.method(Date, 'now', () => record.createdAt + 30_000)
  const state = { ...clear, open_orders_count: 1 }
  assert.deepEqual(reconcile('paper', [a, c]), [])
  assert.deepEqual(reconcile('paper', [a, c], [state], [comp]), [])
  assert.deepEqual(reconcile('paper', [a, { ...c, etf_basket_id: 'other' }], [state]), [])
  assert.deepEqual(reconcile('paper', [a, { ...c, status: 'unknown' }], [state]), [])
  assert.equal(reconcile('paper', [a, c], [state]).length, 1)
  assert.deepEqual(pending(), [])
})

test('R24-P2-02 pre-open preview and trade submit the selected IOC/FOK and agree on the 09:00 queue', async t => {
  mockStorage(t)
  const calls = []
  t.mock.method(globalThis, 'fetch', async (url, init) => {
    const body = JSON.parse(init.body)
    calls.push(body)
    if (url.endsWith('/preview')) return Response.json({
      etf_id: etf.id, tif: body.tif, will_queue_for_open: true, scheduled_open_tw: '今日 09:00',
      legs: [{ symbol: 'AAA', action: 'BUY', current_price: 40, planned_shares: 1000 }], executable_legs_count: 1,
    })
    return Response.json({ etf_id: etf.id, planned_count: 1, queued: true,
      legs: [{ symbol: 'AAA', action: 'BUY', quantity: 1000, status: 'queued' }] })
  })
  for (const tif of ['IOC', 'FOK']) {
    const initial = etfQueuePlan(tif, false, true)
    const request = { action: 'BUY', budget_usd: 100000, tif, queue_for_open: initial.willQueueForOpen }
    const plan = await api.previewCustomETFTrade(etf.id, request, 'paper_tw')
    const { willQueueForOpen, opening } = etfQueuePlan(tif, false, true, plan)
    const { message } = await submitEtfOrder(etf, { ...request, queue_for_open: willQueueForOpen },
      'paper_tw', { current: null }, opening, plan)
    assert.deepEqual(calls.at(-2), { ...request, tif, queue_for_open: true })
    assert.deepEqual(calls.at(-1), calls.at(-2))
    assert.match(message, /今日 09:00.*自動送出/)
    assert.doesNotMatch(message, /08:30|ROD/)
    assert.deepEqual(pending(), [])
  }
})

test('R24-P2-04 cancellation counts include resume plans and never certify more than the reply', () => {
  const outcome = fields => etfCancelOutcome({ etf_id: etf.id, ...fields }, etf.id)
  for (const fields of [{ cancelled: 0 }, { cancelled_count: 0 }, { cancelled: false }]) {
    const result = outcome(fields)
    assert.equal(result.changed, false)
    assert.equal(result.checkRetirement, false)
    assert.match(result.message, /未取消任何項目.*待確認.*自動更新.*核對/)
    assert.doesNotMatch(result.message, /已取消|取消已完成/)
  }
  const partial = outcome({ cancelled_count: 1, cancelled: 2, has_pending_resume: true, queued_comps_count: 1 })
  assert.equal(partial.checkRetirement, false)
  assert.ok(partial.changed && partial.remaining)
  assert.match(partial.message, /已取消 1 筆預約.*仍有效.*自動送出.*仍有 1 筆預約/)
  assert.doesNotMatch(partial.message, /已取消原續送|已取消 2/)
  const onlyPlan = outcome({ cancelled: 1, cancelled_count: 0, resume_cancelled: true })
  assert.ok(onlyPlan.checkRetirement)
  assert.match(onlyPlan.message, /已取消原續送計畫/)
  assert.doesNotMatch(onlyPlan.message, /未取消任何|已取消 1 筆|待確認/)
  const both = outcome({ cancelled: 3, cancelled_count: 2, resume_cancelled: true })
  assert.match(both.message, /已取消原續送計畫.*已取消 2 筆預約/)
  assert.doesNotMatch(both.message, /已取消 3/)
  assert.equal(outcome({ cancelled: 1, cancelled_count: 1, resume_cancelled: false }).checkRetirement, false)
  assert.equal(outcome({ cancelled: true, partial_failure: true }).checkRetirement, false)
  const aggregate = outcome({ cancelled: 2 })
  assert.match(aggregate.message, /已取消 2 項預約或續送計畫.*待確認/)
  assert.doesNotMatch(aggregate.message, /已取消 2 筆預約|已取消續送計畫/)
  assert.match(outcome({ has_pending_resume: false }).message, /沒有待續送計畫/)
  assert.equal(outcome({ cancelled: true, has_pending_resume: false }).checkRetirement, true)
  for (const fields of [{}, { cancelled: -1 }, { cancelled_count: 0.5 }, { cancelled: 3, ok: false },
    { cancelled: true, etf_id: 'other' }, { cancelled: 1, error: '仍有委託待核對' }]) {
    assert.throws(() => outcome(fields))
  }
})

test('R24-P2-04 a stale cancel button never retires a pending key on zero, error or partial response', async t => {
  mockStorage(t)
  let reply
  t.mock.method(globalThis, 'fetch', async url => url.endsWith('/compensations/cancel') ? reply : Response.json({
    ...live, legs: [first, { ...second, status: 'skipped_unknown_order' }], skipped_count: 1, resumable: true,
  }))
  await submitEtfOrder(etf, rebalance, 'paper', { current: null }, undefined, preview)
  const [original] = pending()
  const cancel = () => api.cancelCustomETFCompensations(etf.id, 'paper', true)
  for (reply of [
    Response.json({ etf_id: etf.id, cancelled: 0 }),
    Response.json({ etf_id: etf.id, cancelled: 1, cancelled_count: 1, resume_cancelled: false }),
    Response.json({ etf_id: etf.id, cancelled_count: 1, has_pending_resume: true }),
  ]) {
    const { outcome } = await cancel()
    assert.equal(outcome.checkRetirement, false)
    assert.deepEqual(reconcile('paper', [], [clear]), [])
    assert.equal(pending()[0].etf.retirementPending, undefined)
  }
  for (reply of [
    Response.json({ etf_id: etf.id, cancelled: true, error: '預約處理中' }),
    Response.json({ etf_id: 'other', cancelled: 1 }),
    Response.json({ detail: '無法取消預約' }, { status: 400 }),
    new Response(''),
  ]) {
    await assert.rejects(cancel())
    assert.deepEqual(reconcile('paper', [], [clear]), [])
    assert.equal(pending()[0].key, original.key)
  }
  reply = Response.json({ etf_id: etf.id, cancelled_count: 0, cancelled: 1, resume_cancelled: true })
  const { outcome } = await api.cancelCustomETFCompensations(etf.id, 'paper', false)
  assert.ok(outcome.checkRetirement)
  assert.equal(pending()[0].key, original.key)
  assert.deepEqual(reconcile('paper', [], [clear], [{ ...comp, intent_id: original.key + '|leg:0' }]), [])
  assert.deepEqual(reconcile('paper', [], [{ ...clear, has_unclear_orders: true }]), [])
  assert.equal(reconcile('paper', [], [clear]).length, 1)
  assert.deepEqual(pending(), [])
})
