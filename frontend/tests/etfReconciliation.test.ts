import assert from 'node:assert/strict'
import { test } from 'node:test'
import { api, getUnresolvedUnknownOrders as pending, reconcilePendingUnknownOrders as reconcile } from '../src/api.ts'
import { beginOrderSubmission } from '../src/utils/orderSubmissionGuard.ts'
import { plannedBasket } from '../src/utils/etfPlan.ts'
import { etfReceipt, hasUnresolvedEtfLegs, isRetiredEtfBasket, receiptAfterEtfCancel } from '../src/utils/etfReceipt.ts'
import { submitEtfOrder } from '../src/utils/etfSubmission.ts'
import { etfTifOptions, etfQueuePlan } from '../src/utils/etfTif.ts'
import { etfCancelOutcome } from '../src/utils/etfTradeControls.ts'
import { mockStorage } from './mockStorage.ts'

const storageKey = 'gridtrader_pending_orders_v1'
const etf = { id: 'fund', ticker: 'TEST', constituents: [{ symbol: 'AAA' }, { symbol: 'BBB' }] }
const clear = { id: etf.id, has_pending_resume: false, has_unclear_orders: false, queued_comps_count: 0 }

test('R24-P1-16 reload before either HTTP response promotes the ETF and manual tickets before expiry', async t => {
  mockStorage(t)
  const plan = plannedBasket(etf)
  const basket = beginOrderSubmission('etf', 'paper', 'rebalance', 'etftrade', '再平衡', { etf: plan })
  const manual = beginOrderSubmission('manual_bot', 'paper', 'sell', 'man', '手動賣出', { manualSharesToVerify: 100 })
  const saved = JSON.parse(sessionStorage.getItem(storageKey)!)
  assert.deepEqual(saved.map(row => row.unknownAlert), [false, false])
  // Even a storage re-read in the original page must respect both live requests.
  sessionStorage.setItem(storageKey, JSON.stringify(saved, null, 2))
  assert.deepEqual(pending(), [])
  t.mock.method(Date, 'now', () => saved[1].createdAt + 3 * 3600_000)
  const page = await import('../src/api.ts?reload-before-response')
  const recovered = page.getUnresolvedUnknownOrders()
  assert.deepEqual(recovered, saved.map(row => ({ ...row, unknownAlert: true })))
  assert.deepEqual(JSON.parse(sessionStorage.getItem(storageKey)!), recovered)
  assert.equal(page.getOrCreatePendingOrderKey('etf', 'paper', 'rebalance', 'etftrade', '再平衡'), basket.key)
  const a = { symbol: 'AAA', idempotency_key: basket.key + '|0', status: 'filled' }
  const b = { symbol: 'BBB', idempotency_key: basket.key + '|1', status: 'submitted' }
  const sale = { idempotency_key: manual.key, status: 'filled', quantity: 100 }
  const reconcile = page.reconcilePendingUnknownOrders
  assert.deepEqual(reconcile('paper', [a], [{ ...clear, has_pending_resume: true }]), [])
  assert.deepEqual(reconcile('paper', [a, { ...b, has_pending_resume: true }], [clear]), [])
  assert.deepEqual(reconcile('paper', [a], [clear]), [])
  assert.equal(reconcile('paper', [sale])[0].record.key, manual.key)
  assert.equal(reconcile('paper', [a, b], [{ ...clear, has_pending_resume: true }])[0].record.key, basket.key)
  assert.deepEqual(page.getUnresolvedUnknownOrders(), [])
})

test('R24-P1-16 localStorage recovery persists once, retries a failed write and leaves live tab keys alone', t => {
  mockStorage(t)
  const live = beginOrderSubmission('spot', 'paper', 'live', 'spot', '買進')
  const orphan = { kind: 'spot', accountId: 'paper', sig: 'prior', key: 'interrupted', summary: '賣出',
    createdAt: Date.now(), unknownAlert: false, spotSharesToVerify: 5 }
  localStorage.setItem(storageKey, JSON.stringify([orphan]))
  const writes = t.mock.method(localStorage, 'setItem', () => { throw new Error('quota') })
  assert.deepEqual(pending(), [{ ...orphan, unknownAlert: true }])
  writes.mock.restore()
  assert.deepEqual(pending(), JSON.parse(localStorage.getItem(storageKey)!))
  assert.equal(JSON.parse(sessionStorage.getItem(storageKey)!)[0].unknownAlert, false)
  const retry = beginOrderSubmission('spot', 'paper', 'prior', 'spot', '賣出')
  assert.equal(retry.key, orphan.key)
  assert.equal(retry.hasUnknown(), true)
  retry.clear()
  assert.deepEqual(JSON.parse(localStorage.getItem(storageKey)!), [])
  live.clear()
  // A settled request no longer owns a subsequently restored storage snapshot.
  sessionStorage.setItem(storageKey, JSON.stringify([{ ...orphan, key: live.key }]))
  assert.equal(pending()[0].key, live.key)
})

const sell = { action: 'SELL', sell_ratio_pct: 100, tif: 'DAY' }
const seller = { symbol: 'CCC', action: 'SELL', quantity: 10 }
const queued = { ...seller, id: 'c', status: 'queued' }
const stopped = { etf_id: etf.id, resumable: false, idempotent_replay: true }

test('R24-P1-18 executed compensation-only replies retain every working or unclear seller and its guard', async t => {
  mockStorage(t)
  let result
  t.mock.method(globalThis, 'fetch', async () => Response.json(result, { status: result.http }))
  const fund = { ...etf, constituents: [{ symbol: 'CCC' }] }
  const ref = { current: null }
  for (const status of ['submitted', 'partially_filled', 'pending_submit', 'cancel_pending', 'unknown', 'needs_review']) {
    const order = { ...seller, status, filled_quantity: status === 'partially_filled' ? 4 : 0, comp_id: 'c' }
    result = { ...stopped, http: status === 'cancel_pending' ? 400 : 200,
      planned_count: 1, working_shares: 0, working_count: 0, filled_shares: 0,
      compensations: [{ id: 'c', status: 'executed', order }] }
    assert.equal(isRetiredEtfBasket(result), false)
    assert.equal(hasUnresolvedEtfLegs(result), true)
    const { receipt } = await submitEtfOrder(fund, sell, 'paper', ref)
    assert.ok(receipt.pending && receipt.requiresReconciliation && !receipt.cancelled)
    assert.equal(receipt.rows.length, 1)
    assert.equal(receipt.rows[0].leg.status, status)
    assert.equal(receipt.rows[0].leg.action, 'SELL')
    assert.equal(receipt.rows[0].leg.symbol, 'CCC')
    assert.equal(receipt.queued, 0)
    assert.doesNotMatch(receipt.guidance, /不會再送出|預計於/)
    if (['submitted', 'partially_filled', 'cancel_pending'].includes(status)) {
      assert.equal(receipt.workingCount, 1)
      assert.match(receipt.summary, /掛單中 1 筆/)
      assert.equal(receipt.rows[0].working, 10 - order.filled_quantity)
      if (status === 'partially_filled') assert.match(receipt.quantities, /已成交 4 股，掛單中 6 股/)
      if (status === 'cancel_pending') assert.match(receipt.rows[0].text, /撤單確認中/)
    } else {
      assert.ok(receipt.unknown)
      assert.match(receipt.rows[0].text, /待核對|送單中/)
    }
    assert.equal(pending()[0].key, ref.current.key)
    assert.deepEqual(reconcile('paper', [], [{ ...result, idempotency_key: ref.current.key }]), [])
  }
  result = { ...stopped, http: 200, compensations: [{ ...queued, status: 'executed',
    order: { ...seller, status: 'cancelled' } }] }
  assert.ok((await submitEtfOrder(fund, sell, 'paper', ref)).receipt.cancelled)
  assert.deepEqual(pending(), [])
})

test('R24-P1-18 compensation-only split orders survive merging without duplicating a leg already reported', () => {
  const split = [0, 1].map(i => ({ ...queued, status: 'executed',
    order: { ...seller, status: 'submitted', quantity: i ? 100 : 1000, idempotency_key: 'comp:c|twleg|' + i } }))
  const leg = { ...seller, quantity: 1000, status: 'submitted', order: split[0].order, compensation_id: 'c' }
  const receipt = etfReceipt({ ...stopped, legs: [leg], compensations: split }, 'paper_tw')
  assert.equal(receipt.rows.length, 2)
  assert.equal(receipt.workingCount, 2)
  assert.match(receipt.quantities, /掛單中 1,100 股/)
  const cached = { ...leg, status: 'queued', working_shares: 0, order: null }
  const replay = etfReceipt({ ...stopped, legs: [cached], compensations: [split[0]] }, 'paper_tw')
  assert.equal(replay.queued, 0)
  assert.equal(replay.workingCount, 1)
  assert.match(replay.rows[0].text, /掛單中 1,000 股/)
})

const a = { symbol: 'AAA', idempotency_key: 'child-A', status: 'filled' }
const mixed = { ...stopped, planned_count: 3, etf_basket_id: 'basket',
  legs: [{ ...a, order: a }, { symbol: 'BBB', status: 'cancelled' },
    { ...seller, status: 'queued', compensation_id: 'c' }],
  compensations: [{ ...queued, idempotency_key: 'dispatch-key' }] }

test('S3-NEW-P2-05 a legacy basket and symbol suffice only in the absence of conflicting compensation evidence', async t => {
  mockStorage(t)
  t.mock.method(globalThis, 'fetch', async () => Response.json({ ...mixed, compensations: undefined }))
  await submitEtfOrder(etf, sell, 'paper', { current: null })
  const [record] = pending()
  t.mock.method(Date, 'now', () => record.createdAt + 20_000)
  const c = { ...seller, etf_basket_id: 'basket', idempotency_key: 'legacy-child', status: 'filled' }
  for (const mismatch of [{ comp_id: 'other' }, { idempotency_key: 'comp:cc' }, { etf_basket_id: 'other' },
    { symbol: 'BBB' }, { bot_id: 'other' }]) {
    assert.deepEqual(reconcile('paper', [a, { ...c, ...mismatch }], [clear]), [])
  }
  assert.equal(reconcile('paper', [a, c], [clear])[0].record.key, record.key)
  assert.deepEqual(pending(), [])
})

test('S3-NEW-P2-05 mixed cancellation settles via comp_id, compensation key, or split keys without a parent replay', async t => {
  mockStorage(t)
  let now = Date.now()
  t.mock.method(Date, 'now', () => now)
  t.mock.method(globalThis, 'fetch', async () => Response.json(mixed))
  for (const dispatched of [
    { comp_id: 'c', status: 'submitted' },
    { comp_id: 'c', idempotency_key: 'opaque', status: 'partially_filled' },
    { idempotency_key: 'dispatch-key', status: 'cancelled' },
    { idempotency_key: 'comp:c', status: 'filled' },
    { idempotency_key: 'comp:c|twleg|0', status: 'filled' },
    { idempotency_key: 'comp:c', comp_id: 'c', etf_basket_id: 'basket', status: 'submitted' },
  ]) {
    await submitEtfOrder(etf, sell, 'paper', { current: null })
    const [record] = pending()
    const c = { ...seller, ...dispatched }
    const state = { ...clear, open_orders_count: Number(['submitted', 'partially_filled'].includes(c.status)) }
    now += 30_000
    assert.deepEqual(reconcile('paper', [a, c]), [])
    assert.deepEqual(reconcile('paper', [a, c], [state], [{ id: 'c', status: 'processing' }]), [])
    assert.deepEqual(reconcile('paper', [a, c], [state], [{ id: 'c', status: 'failed', wait_code: 'unknown_reconcile' }]), [])
    assert.deepEqual(reconcile('paper', [a, c], [{ ...state, etf_basket_id: 'basket', has_pending_resume: true }]), [])
    assert.deepEqual(reconcile('paper', [a, c], [{ ...state, has_unclear_orders: true }]), [])
    assert.deepEqual(reconcile('paper', [c, c], [state]), [])
    for (const mismatch of [
      { symbol: 'DDD' }, { bot_id: 'other' }, { etf_basket_id: 'other' }, { comp_id: 'cc' },
      { status: 'pending_submit' }, { status: 'cancel_pending' }, { status: 'needs_review' }, { status: 'unknown' },
    ]) assert.deepEqual(reconcile('paper', [a, { ...c, ...mismatch }], [state]), [])
    for (const key of ['comp:cc', 'comp:c|other', 'comp:c|twleg|', 'dispatch-key-extra', 'unrelated']) {
      assert.deepEqual(reconcile('paper', [a, { ...seller, status: 'filled', idempotency_key: key }], [clear]), [])
    }
    const odd = { ...seller, idempotency_key: 'comp:c|twleg|1', status: 'unknown' }
    assert.deepEqual(reconcile('paper', [a, c, odd], [state]), [])
    const split = c.idempotency_key === 'comp:c|twleg|0'
    if (split) assert.deepEqual(reconcile('paper', [a, c, { ...odd, status: 'filled' }], [state]), [])
    const complete = split ? [a, { ...c, quantity: 8 }, { ...odd, quantity: 2, status: 'filled' }] : [a, c]
    assert.equal(reconcile('paper', complete, [{ ...state, etf_basket_id: 'another', has_pending_resume: true }])[0].record.key, record.key)
    assert.deepEqual(pending(), [])
  }
})

test('S3-NEW-P2-04 pre-open IOC/FOK survive preview failure and loading through a fresh preview and POST', async t => {
  mockStorage(t)
  const session = { is_rth: false, is_preopen_auction: true, can_execute_rth_now: false }
  const plan = { etf_id: etf.id, executable_legs_count: 1, legs: [{ ...seller, current_price: 50, planned_shares: 1000 }] }
  const calls = []
  t.mock.method(globalThis, 'fetch', async (url, init) => {
    const body = JSON.parse(init.body)
    calls.push(body)
    if (calls.length === 1) return new Response('', { status: 503 })
    if (url.endsWith('/preview')) return Response.json({ ...plan, tif: body.tif, will_queue_for_open: true })
    return Response.json({ etf_id: etf.id, planned_count: 1, legs: [queued] })
  })
  for (const selected of ['IOC', 'FOK']) {
    calls.length = 0
    const request = preview => {
      const options = etfTifOptions(true, session, preview, false, selected)
      const tif = options.includes(selected) ? selected : options[0]
      const queue = etfQueuePlan(tif, false, true, preview)
      return { ...sell, tif, queue_for_open: queue.willQueueForOpen }
    }
    const preview = current => api.previewCustomETFTrade(etf.id, request(current), 'paper_tw')
    await assert.rejects(preview(plan))
    assert.deepEqual(request(null), { ...sell, tif: selected, queue_for_open: true })
    const fresh = await preview(null)
    await submitEtfOrder(etf, request(fresh), 'paper_tw', { current: null }, '今日 09:00', fresh)
    assert.deepEqual(calls, Array(3).fill({ ...sell, tif: selected, queue_for_open: true }))
    assert.deepEqual(etfTifOptions(true, session, null, false, selected), ['ROD', selected])
    assert.equal(request({ ...fresh, legs: [{ ...seller, planned_shares: 1100 }] }).tif, 'ROD')
    assert.deepEqual(etfTifOptions(false, undefined, null, false, selected), ['DAY', 'ATC'])
  }
})

test('S3-NEW-P2-06 successful single and bulk cancellation retire stale schedules including partial changes', () => {
  const receipt = etfReceipt({ etf_id: etf.id, legs: [mixed.legs[2]], queued: true, planned_count: 1,
    scheduled_open_tw: '今日 09:00' }, 'paper_tw')
  assert.match(receipt.guidance, /預計於.*自動送出/)
  assert.equal(receiptAfterEtfCancel(receipt, receipt, true, 'c'), null)
  assert.equal(receiptAfterEtfCancel(receipt, receipt, true, 'other'), receipt)
  const newer = { ...receipt }
  assert.equal(receiptAfterEtfCancel(newer, receipt, true, 'c'), newer)
  const legacy = etfReceipt({ etf_id: etf.id, legs: [], queued_count: 1 }, 'paper_tw')
  assert.equal(receiptAfterEtfCancel(legacy, legacy, true, 'c'), null)
  for (const response of [{ cancelled_count: 1 }, { cancelled_count: 1, queued_comps_count: 1, partial_failure: true }]) {
    const outcome = etfCancelOutcome(response, etf.id)
    assert.equal(receiptAfterEtfCancel(receipt, receipt, outcome.changed), null)
    assert.equal(receiptAfterEtfCancel(newer, receipt, outcome.changed), newer)
  }
  const unchanged = etfCancelOutcome({ cancelled_count: 0 }, etf.id)
  assert.equal(receiptAfterEtfCancel(receipt, receipt, unchanged.changed), receipt)
  const filled = etfReceipt({ etf_id: etf.id, legs: [{ ...seller, status: 'filled' }] }, 'paper')
  assert.equal(receiptAfterEtfCancel(filled, filled, true), filled)
})

test('S3-NEW-P2-06 retiring a queued receipt does not dismiss the unresolved order or advertise stale schedules', async t => {
  mockStorage(t)
  t.mock.method(globalThis, 'fetch', async () => Response.json(mixed))
  const { receipt } = await submitEtfOrder(etf, sell, 'paper', { current: null })
  const [record] = pending()
  assert.match(receipt.guidance, /自動送出/)
  assert.equal(receiptAfterEtfCancel(receipt, receipt, true, 'c'), null)
  assert.deepEqual(pending(), [record])
  assert.doesNotMatch(record.reason, /已預約|自動送出/)
})

test('S3-NEW-P3-01 each rejected leg displays its own translated reason without diagnostics or internal identifiers', () => {
  const rejected = { ...seller, status: 'rejected' }
  const receipt = etfReceipt({ etf_id: etf.id, rejected_count: 6, legs: [
    { ...rejected, message: '可賣股數不足，請核對可賣庫存。' },
    { ...rejected, symbol: 'BBB', message: 'BROKER_UNHEALTHY' },
    { ...rejected, message: '委託價超出上限（HTTP 503 bad gateway）' },
    { ...rejected, message: 'insufficient funds' },
    { ...rejected, order: { note: 'REJ-b57ae 股數不足' } },
    { ...rejected, message: 'INTERNAL_UNMAPPED_CODE' },
    { ...seller, status: 'filled', message: '錯誤訊息' },
  ] }, 'paper')
  const labels = receipt.rows.map(r => r.text)
  assert.match(labels[0], /遭拒單.*可賣股數不足.*核對可賣庫存/)
  assert.match(labels[1], /遭拒單.*券商連線異常/)
  assert.match(labels[2], /遭拒單.*委託價超出上限/)
  assert.match(labels[3], /遭拒單.*可用餘額不足/)
  assert.match(labels[4], /遭拒單.*股數不足/)
  assert.match(labels[5], /遭拒單.*歷史委託核對/)
  assert.equal(labels[6], '已成交 10 股')
  assert.doesNotMatch(labels.join(''), /[a-z_]|錯誤訊息/i)
})
