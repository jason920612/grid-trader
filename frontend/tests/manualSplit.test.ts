import assert from 'node:assert/strict'
import { test } from 'node:test'
import { getUnresolvedUnknownOrders as pending, reconcilePendingUnknownOrders as reconcile } from '../src/api.ts'
import { manualReceiptUnknown, submitManualBotOrder } from '../src/utils/manualBotOrder.ts'
import { mockStorage } from './mockStorage.ts'

const bot = { id: 'tw', symbol: '2330', tranches: [], total_shares: 1200 }
const lot = { symbol: bot.symbol, status: 'submitted', quantity: 1000 }
const odd = { symbol: bot.symbol, status: 'filled', quantity: 200 }
const ack = {
  order: lot, event: 'order_submitted', unknown: false, requested_quantity: 1200,
  partial_failure: true, sent_quantity: 1000, failed_quantity: 200, message: '已送出 1,000 股，尚有 200 股未送出',
}

test('R24-P1-17 every split representation can override the first-leg ACK and contradictory unsent errors', async t => {
  mockStorage(t)
  const keys: string[] = []
  const cases = [
    { split_results: [{ order: lot }, { event: 'order_needs_review', order: odd }] },
    { split_results: [{ order: lot }, { order: { ...odd, status: 'needs_review' } }] },
    { split_results: [lot, { ...odd, status: 'unknown' }] },
    { split_results: [{ order: lot }, { event: 'order_unknown', order: odd }] },
    { orders: [lot, { ...odd, status: 'needs_review' }], split_results: [lot, odd] },
    { orders: [lot, odd], split_results: [lot, { ...odd, status: 'needs_review' }] },
    { split_results: [{ order: lot }, { orders: [{ ...odd, status: 'pending_submit' }] }] },
    { orders: [lot, { ...odd, status: 'unknown' }], split_orders: [lot, odd] },
  ]
  let body
  let status = 200
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return Response.json(body, { status })
  })
  for (status of [200, 400]) {
    for (const sample of cases) {
      body = { ...ack, ...sample, definitely_unsent: status === 400 }
      assert.ok(manualReceiptUnknown(body))
      const { result, message } = await submitManualBotOrder(bot, 'SELL', 'shioaji_tw_live')
      assert.equal(result, undefined)
      assert.match(message, /結果不明.*自動核對.*歷史委託.*大戶投.*切勿重複送單/)
      if (JSON.stringify(sample).includes('needs_review')) assert.match(message, /待核對/)
      assert.doesNotMatch(message, /未送|下單失敗|已送出|needs_review|unknown/)
      assert.equal(pending()[0].key, keys[0])
      assert.equal(pending()[0].manualSplitCount, 2)
      assert.equal(pending()[0].manualSharesToVerify, 1200)
    }
  }
  const [record] = pending()
  t.mock.method(Date, 'now', () => record.createdAt + 20_000)
  const a = { ...lot, idempotency_key: record.key + '|twleg|0' }
  const b = { ...odd, idempotency_key: record.key + '|twleg|1' }
  for (const orders of [[a], [{ ...a, quantity: 1200 }], [a, { ...b, status: 'needs_review' }]]) {
    assert.deepEqual(reconcile('shioaji_tw_live', orders), [])
  }
  status = 200
  body = { order: lot, idempotent_replay: true }
  assert.match((await submitManualBotOrder(bot, 'SELL', 'shioaji_tw_live')).message, /結果不明/)
  assert.equal(new Set(keys).size, 1)
  assert.equal(reconcile('shioaji_tw_live', [a, b]).length, 1)
  assert.deepEqual(pending(), [])
})

test('R24-P1-17 a complete replay settles the same key without double-counting the first order', async t => {
  mockStorage(t)
  const keys: string[] = []
  let body
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return Response.json(body)
  })
  for (const confirmed of [{ orders: [lot, odd] }, { split_results: [{ order: lot }, { order: odd }] }]) {
    body = { ...ack, split_results: [{ order: lot }, { event: 'order_needs_review', order: odd }] }
    await submitManualBotOrder(bot, 'BUY', 'paper_tw')
    assert.equal(pending().length, 1)
    body = { order: lot, idempotent_replay: true, ...confirmed }
    const { result } = await submitManualBotOrder(bot, 'BUY', 'paper_tw')
    assert.ok(result?.idempotent_replay)
    assert.equal(keys.at(-1), keys.at(-2))
    assert.deepEqual(pending(), [])
  }
  assert.notEqual(keys[0], keys[2])
})
