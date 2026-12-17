import assert from 'node:assert/strict'
import { test } from 'node:test'
import { formatReconciledAlertSummary, getUnresolvedUnknownOrders } from '../src/api.ts'
import { plannedBasket } from '../src/utils/etfPlan.ts'
import { submitEtfOrder } from '../src/utils/etfSubmission.ts'
import { beginOrderSubmission } from '../src/utils/orderSubmissionGuard.ts'
import { mockStorage } from './mockStorage.ts'

const fund = { id: 'fund', ticker: 'TEST', constituents: [{ symbol: 'AAA' }, { symbol: 'BBB' }] }
const live = { id: fund.id, has_unclear_orders: false, has_pending_resume: false, queued_comps_count: 0 }
const sell = { symbol: 'AAA', action: 'SELL', planned_shares: 10 }
const buy = { symbol: 'BBB', action: 'BUY', planned_shares: 5 }
const hold = { ...buy, action: 'HOLD' }
const started = Date.parse('2026-12-16T10:00:00.000Z')
const reservation = {
  id: 'server-comp', source: 'custom_etf', etf_trade_action: 'REBALANCE', custom_etf_id: fund.id,
  action: 'SELL', symbol: 'AAA', quantity: 10, status: 'queued', etf_basket_id: 'server-basket',
  created_at: new Date(started + 100).toISOString(),
}

async function reload(t, legs = [sell, hold], copies = 1) {
  mockStorage(t)
  let now = started
  t.mock.method(Date, 'now', () => now)
  const etf = plannedBasket(fund, { action: 'REBALANCE', executable_legs_count: 2, legs })
  for (let i = 0; i < copies; i++) {
    beginOrderSubmission('etf', 'paper', 'trade-' + i, 'etftrade', '再平衡', { etf })
  }
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  const page = await import('../src/api.ts?before-ack=' + encodeURIComponent(t.name))
  const pending = page.getUnresolvedUnknownOrders
  const reconcile = page.reconcilePendingUnknownOrders
  assert.equal(pending().length, copies)
  assert.deepEqual(reconcile('paper', [], [live], [reservation]), [])
  now += 60_000
  return { pending, reconcile, key: pending()[0].key }
}

test('R28 S3-R24-P1-16 pre-response reload only requires executable BUY/SELL orders, never HOLD or zero shares', async t => {
  const { pending, reconcile, key } = await reload(t, [sell, hold, { ...buy, planned_shares: 0 },
    { ...sell, symbol: 'CCC', planned_shares: -1 }])
  assert.equal(pending()[0].etf.plannedCount, 1)
  assert.equal(pending()[0].etf.expectedMinChildren, 1)
  const a = { ...sell, idempotency_key: key + '|etf|AAA|SELL', status: 'submitted', quantity: 10 }
  for (const change of [{ action: 'BUY' }, { status: 'unknown' }, { status: 'cancel_pending' },
    { symbol: 'BBB' }, { custom_etf_id: 'other' }, { idempotency_key: key + '-old' }]) {
    assert.deepEqual(reconcile('paper', [{ ...a, ...change }], [live]), [])
  }
  assert.deepEqual(reconcile('paper', [a]), [])
  assert.deepEqual(reconcile('paper', [a, { ...buy, idempotency_key: key + '|1', status: 'needs_review' }], [live]), [])
  assert.equal(reconcile('paper', [a], [{ ...live, open_orders_count: 1 }])[0].record.key, key)
  assert.deepEqual(pending(), [])
})

test('R28 S3-R24-P1-16 an empty or entirely untradable preview creates neither a request nor an expectation', async t => {
  mockStorage(t)
  const fetch = t.mock.method(globalThis, 'fetch', async () => Response.json({}))
  for (const legs of [[], [hold], [{ ...buy, planned_shares: 0 }, { ...sell, planned_shares: -1 }]]) {
    const preview = { legs, executable_legs_count: 0 }
    assert.deepEqual(plannedBasket(fund, preview).children, [])
    const ref = { current: null }
    const { message } = await submitEtfOrder(fund, { action: 'REBALANCE' }, 'paper', ref, undefined, preview)
    assert.match(message, /未送出.*核對預覽/)
    assert.equal(ref.current, null)
  }
  assert.equal(fetch.mock.callCount(), 0)
  assert.equal(sessionStorage.getItem('gridtrader_pending_orders_v1'), null)
})

test('R28 S3-R24-P1-16 a new reservation with no original key clears only its own clean, complete basket', async t => {
  const { reconcile, pending, key } = await reload(t)
  const queued = { ...live, queued_comps_count: 1 }
  const check = (row, state = queued) => reconcile('paper', [], [state], [row])
  assert.deepEqual(reconcile('paper_tw', [], [queued], [reservation]), [])
  for (const patch of [{ custom_etf_id: 'wrong' }, { source: 'bot' }, { action: 'BUY' }, { symbol: 'BBB' },
    { etf_trade_action: 'BUY' }, { etf_basket_id: '' }, { quantity: 0 }, { created_at: new Date(started - 1).toISOString() },
    { created_at: undefined }, { created_at: 'invalid' }, { created_at: new Date(started + 3600_000).toISOString() },
    { idempotency_key: 'etftrade-other|1' }, { wait_code: 'unknown_reconcile', status: 'failed' },
    { wait_code: 'basket_reconcile' }, { status: 'pending_submit' }, { status: 'unknown' },
    { status: 'needs_review' }, { order: { status: 'unknown' } }]) {
    assert.deepEqual(check({ ...reservation, ...patch }), [])
  }
  for (const patch of [{ id: 'other' }, { has_pending_resume: true }, { needs_review_count: 1 },
    { has_unclear_orders: true }, { has_cancellable_remainder: true },
    { open_orders_count: 1 }, { has_unclear_orders: undefined }]) {
    assert.deepEqual(check(reservation, { ...queued, ...patch }), [])
  }
  assert.deepEqual(reconcile('paper', [], [queued], [reservation, { ...reservation, id: 'other', etf_basket_id: 'other' }]), [])
  for (const order of [{ comp_id: reservation.id }, { idempotency_key: 'comp:' + reservation.id + '|twleg|0' }]) {
    assert.deepEqual(reconcile('paper', [{ ...order, status: 'needs_review' }], [queued], [reservation]), [])
  }
  const resolved = check(reservation, { ...queued, queued_comps_count: 2 })
  assert.equal(resolved[0].record.key, key)
  assert.match(formatReconciledAlertSummary(resolved), /已排隊.*取消/)
  assert.deepEqual(pending(), [])
})

test('R28 S3-R24-P1-16 confirmed orders and completed compensations can jointly prove one rebalance, never two batches', async t => {
  const { reconcile, key } = await reload(t, [sell, buy])
  const closed = { ...reservation, status: 'executed' }
  const order = { ...buy, idempotency_key: 'comp:child', etf_basket_id: reservation.etf_basket_id, etf_id: fund.id,
    quantity: 5, status: 'filled', created_at: reservation.created_at }
  assert.deepEqual(reconcile('paper', [], [live], [closed]), [])
  assert.deepEqual(reconcile('paper', [order], [live]), [])
  for (const patch of [{ etf_basket_id: 'other' }, { status: 'cancel_pending' }, { status: 'needs_review' },
    { comp_id: 'different' }, { action: 'SELL' }, { etf_id: 'other' }]) {
    assert.deepEqual(reconcile('paper', [{ ...order, ...patch }], [live], [closed]), [])
  }
  assert.deepEqual(reconcile('paper', [order], [live], [{ ...closed, wait_code: 'unknown_reconcile' }]), [])
  assert.equal(reconcile('paper', [order], [live], [closed])[0].record.key, key)
})

test('R28 S3-R24-P1-16 concurrent submissions need an explicit link, not just the same constituents', async t => {
  const { pending, reconcile, key } = await reload(t, [sell], 2)
  const state = { ...live, queued_comps_count: 1 }
  assert.deepEqual(reconcile('paper', [], [state], [reservation]), [])
  const direct = { ...reservation, idempotency_key: key + '|0', created_at: undefined }
  assert.deepEqual(reconcile('paper', [], [state], [direct]).map(r => r.record.key), [key])
  assert.equal(pending().length, 1)
  assert.deepEqual(reconcile('paper', [], [state], [direct]), [])
})

test('R28 S3-R24-P1-16 a split needs both lots or a single reservation covering their total quantity', async t => {
  const { reconcile, key } = await reload(t, [{ ...sell, planned_shares: 1100, tw_legs: [{ quantity: 1000 }, { quantity: 100 }] }])
  const lot = { ...reservation, quantity: 1000 }
  const state = { ...live, queued_comps_count: 1 }
  assert.deepEqual(reconcile('paper', [], [state], [lot]), [])
  assert.deepEqual(reconcile('paper', [], [state], [lot, lot]), [])
  const dispatched = { ...lot, idempotency_key: 'comp:' + lot.id, comp_id: lot.id, status: 'submitted' }
  assert.deepEqual(reconcile('paper', [dispatched], [live], [{ ...lot, status: 'executed' }]), [])
  assert.equal(reconcile('paper', [], [state], [{ ...lot, quantity: 1100 }])[0].record.key, key)
})

test('R28 S3-R24-P1-16 one fresh order-only batch can settle the missing receipt, a pre-existing order cannot', async t => {
  const { reconcile, key } = await reload(t, [sell, buy])
  const a = { ...reservation, comp_id: 'a', idempotency_key: 'comp:a', status: 'submitted' }
  const b = { ...a, ...buy, quantity: 5, comp_id: 'b', idempotency_key: 'comp:b', status: 'filled' }
  const old = new Date(started - 86_400_000).toISOString()
  assert.deepEqual(reconcile('paper', [a, b].map(row => ({ ...row, created_at: old })), [live]), [])
  assert.deepEqual(reconcile('paper', [a, { ...b, etf_basket_id: 'wrong' }], [live]), [])
  assert.equal(reconcile('paper', [a, b], [live])[0].record.key, key)
})

test('R29 a filled instant buy clears alongside another reservation for the same ETF and symbol', async t => {
  const { reconcile, key, pending } = await reload(t, [buy])
  const state = { ...live, queued_comps_count: 1 }
  const filled = { ...buy, idempotency_key: key + '|0', quantity: 5, status: 'filled',
    etf_basket_id: 'today', custom_etf_id: fund.id }
  const older = { ...reservation, ...buy, quantity: 5, intent_id: key + '-old|leg:0' }
  const uncertain = { ...filled, idempotency_key: 'comp:old', status: 'needs_review' }
  assert.deepEqual(reconcile('paper', [filled, uncertain], [state], [older]), [])
  assert.deepEqual(reconcile('paper', [filled], [state], [{ ...older, etf_basket_id: 'today',
    intent_id: key + '|leg:1', wait_code: 'basket_reconcile' }]), [])
  for (const link of [{ intent_id: key + '|leg:0', etf_basket_id: undefined },
    { intent_id: undefined, etf_basket_id: 'today' }]) {
    assert.deepEqual(reconcile('paper', [filled], [state], [{ ...older, ...link }]), [])
  }
  assert.deepEqual(reconcile('paper', [filled], [state], null), [])
  const foreign = { ...uncertain, etf_basket_id: 'older' }
  const review = { ...state, has_unclear_orders: true, needs_review_count: 1, open_orders_count: 1 }
  assert.deepEqual(reconcile('paper', [filled, foreign], [{ ...review, needs_review_count: 2 }], [older]), [])
  assert.deepEqual(reconcile('paper', [filled, uncertain, foreign], [review], [older]), [])
  const result = reconcile('paper', [filled, foreign], [review], [older])
  assert.deepEqual(result.map(r => r.confirmedStatuses), [['filled']])
  assert.deepEqual(pending(), [])
})

test('R29 an intent identifies exactly one submission even with concurrent tabs and no timestamps', async t => {
  const { reconcile, pending } = await reload(t, [sell], 2)
  const [one, two] = pending()
  const queue = { ...reservation, created_at: undefined }
  const first = reconcile('paper', [], [live], [{ ...queue, intent_id: one.key + '|leg:0' }])
  assert.deepEqual(first.map(r => r.record.key), [one.key])
  const second = reconcile('paper', [], [live], [{ ...queue, intent_id: two.key, etf_basket_id: undefined }])
  assert.deepEqual(second.map(r => r.record.key), [two.key])
  assert.deepEqual(pending(), [])
})

test('R29 a nearby reservation with another intent or different per-leg shares is never proof', async t => {
  const { reconcile, key } = await reload(t, [sell, buy])
  const b = { ...reservation, ...buy, id: 'buy', quantity: 5 }
  const check = (a, other = b) => reconcile('paper', [], [live], [a, other])
  for (const intent_id of [key + '-other|leg:0', 'other|leg:0']) {
    assert.deepEqual(check({ ...reservation, intent_id }), [])
  }
  for (const quantity of [9, 11, 0, undefined, 10.5, '10']) {
    assert.deepEqual(check({ ...reservation, quantity }), [])
  }
  assert.deepEqual(check({ ...reservation, quantity: 9 }, { ...b, quantity: 6 }), [])
  assert.deepEqual(check(reservation, { ...b, quantity: 4 }), [])
  assert.deepEqual(check(reservation, { ...b, created_at: new Date(started + 31_000).toISOString() }), [])
  assert.deepEqual(check(reservation).map(r => r.record.key), [key])
})

test('R29 legacy TW round and odd lots must cover the exact planned shares', async t => {
  const { reconcile, key } = await reload(t, [{ ...sell, planned_shares: 1100, tw_legs: [{ quantity: 1000 }, { quantity: 100 }] }])
  const lot = { ...reservation, quantity: 1000 }
  const odd = { ...reservation, quantity: 100, id: 'odd' }
  assert.deepEqual(reconcile('paper', [], [live], [lot, { ...odd, quantity: 99 }]), [])
  assert.deepEqual(reconcile('paper', [], [live], [lot, { ...odd, quantity: 101 }]), [])
  assert.equal(reconcile('paper', [], [live], [lot, odd])[0].record.key, key)
})

test('R29 a truncated lot breakdown never replaces planned_shares as legacy proof', async t => {
  const { reconcile, key } = await reload(t, [{ ...sell, planned_shares: 1100, tw_legs: [{ quantity: 1000 }] }])
  assert.deepEqual(reconcile('paper', [], [live], [{ ...reservation, quantity: 1000 }]), [])
  const confirmed = { ...reservation, quantity: 1100, intent_id: key + '|leg:0' }
  assert.equal(reconcile('paper', [], [live], [confirmed])[0].record.key, key)
})

test('R30 live remainder and resume flags follow the matching order, basket or compensation intent only', async t => {
  const { reconcile, pending } = await reload(t, [sell], 2)
  const [one, two] = pending()
  const state = { ...live, has_pending_resume: true, has_cancellable_remainder: true, has_unclear_orders: true }
  const other = { ...reservation, etf_basket_id: 'other', intent_id: 'older|leg:01',
    status: 'failed', wait_code: 'unknown_reconcile' }
  const order = { ...reservation, idempotency_key: one.key + '|0', status: 'filled', etf_basket_id: 'own' }
  for (const patch of [{ has_pending_resume: true }, { has_cancellable_remainder: true }]) {
    assert.deepEqual(reconcile('paper', [{ ...order, ...patch }], [state], [other]), [])
  }
  assert.deepEqual(reconcile('paper', [order], [state], [other,
    { ...reservation, id: 'mine', etf_basket_id: 'own', wait_code: 'basket_reconcile' }]), [])
  assert.deepEqual(reconcile('paper', [order], [state], [other]).map(r => r.record.key), [one.key])
  const comp = { ...reservation, id: 'mine', etf_basket_id: undefined, intent_id: two.key + '|leg:01' }
  assert.deepEqual(reconcile('paper', [], [state], [other, { ...comp, wait_code: 'unknown_reconcile' }]), [])
  assert.deepEqual(reconcile('paper', [], [state], [other, comp]).map(r => r.record.key), [two.key])
  assert.deepEqual(pending(), [])
})

test('R31 exact and delimited immediate keys isolate completed orders from unrelated ETF-wide schedules', async t => {
  const { reconcile, pending } = await reload(t, [sell], 2)
  const [one, two] = pending()
  const state = { ...live, has_pending_resume: true, has_cancellable_remainder: true }
  for (const [record, suffix] of [[one, ''], [two, '|etf|AAA|SELL']]) {
    const order = { symbol: 'AAA', action: 'SELL', quantity: 10, status: 'filled', custom_etf_id: fund.id,
      idempotency_key: record.key + suffix }
    for (const patch of [{ has_pending_resume: true }, { has_cancellable_remainder: true }, { quantity: 9 },
      { status: 'pending_submit' }, { idempotency_key: record.key + '-other' }]) {
      assert.deepEqual(reconcile('paper', [{ ...order, ...patch }], [state]), [])
    }
    assert.deepEqual(reconcile('paper', [order], [{ ...state, idempotency_key: record.key }]), [])
    assert.deepEqual(reconcile('paper', [order], [state]).map(r => r.record.key), [record.key])
  }
  assert.deepEqual(pending(), [])
})

test('R31 a keyed immediate receipt respects its own pending flags and ignores the nested ETF schedule', async t => {
  const { reconcile, key } = await reload(t, [sell])
  const receipt = { idempotency_key: key, planned_count: 1,
    etf: { ...live, has_pending_resume: true, has_cancellable_remainder: true },
    legs: [{ symbol: 'AAA', action: 'SELL', quantity: 10, status: 'filled',
      order: { status: 'filled', idempotency_key: key + '|etf|AAA|SELL' } }] }
  for (const flag of ['has_pending_resume', 'has_cancellable_remainder']) {
    assert.deepEqual(reconcile('paper', [], [{ ...receipt, [flag]: true }]), [])
  }
  assert.deepEqual(reconcile('paper', [], [receipt]).map(r => r.record.key), [key])
})

test('R31 a finalized compensation keeps its trimmed execution quantity across reload and split dispatch', async t => {
  const { reconcile, key } = await reload(t, [{ ...sell, planned_shares: 1200 }])
  const comp = { ...reservation, status: 'executed', intent_id: key + '|leg:0', quantity: 1200, planned_exec_qty: 1100 }
  const board = { idempotency_key: 'comp:' + comp.id, comp_id: comp.id, quantity: 1000, symbol: 'AAA',
    action: 'SELL', status: 'filled' }
  const odd = { ...board, idempotency_key: board.idempotency_key + '|twleg|1', quantity: 100 }
  assert.deepEqual(reconcile('paper', [board], [live], [comp]), [])
  assert.deepEqual(reconcile('paper', [board, { ...odd, quantity: 200 }], [live], [comp]), [])
  assert.deepEqual(reconcile('paper', [board, odd], [live], [comp]).map(r => r.record.key), [key])
})

test('R30 a direct intent cannot silently lose shares, shift them to another symbol or reverse a side', async t => {
  const { reconcile, key, pending } = await reload(t, [sell, buy])
  const a = { ...reservation, intent_id: key + '|leg:01' }
  const b = { ...reservation, symbol: 'BBB', action: 'BUY', id: 'b', quantity: 5, intent_id: key + '|leg:02' }
  const check = (first, second = b) => reconcile('paper', [], [live], [first, second])
  for (const quantity of [0, undefined, 9, 11, 9.5]) assert.deepEqual(check({ ...a, quantity }), [])
  assert.deepEqual(check({ ...a, quantity: 9 }, { ...b, quantity: 6 }), [])
  assert.deepEqual(check({ ...a, action: 'BUY' }), [])
  assert.deepEqual(check({ ...a, quantity: 8, planned_exec_qty: 9 }), [])
  assert.deepEqual(pending().map(r => r.key), [key])
  assert.deepEqual(check(a).map(r => r.record.key), [key])
})

test('R30 a verified execution trim on a reservation or order supersedes only its own tentative quantity', async t => {
  const { reconcile, pending } = await reload(t, [sell, buy], 2)
  const [one, two] = pending()
  const a = { ...reservation, intent_id: one.key + '|leg:01', planned_exec_qty: 8, status: 'executed' }
  const b = { ...reservation, id: 'b', intent_id: one.key + '|leg:02', symbol: 'BBB', action: 'BUY', quantity: 5 }
  const dispatch = { idempotency_key: 'comp:' + a.id, symbol: 'AAA', action: 'SELL', status: 'partially_filled',
    quantity: 8, filled_quantity: 3 }
  assert.deepEqual(reconcile('paper', [{ ...dispatch, quantity: 3 }], [live], [a, b]), [])
  assert.deepEqual(reconcile('paper', [dispatch], [live], [a, { ...b, quantity: 4 }]), [])
  assert.deepEqual(reconcile('paper', [dispatch], [live], [a, b]).map(r => r.record.key), [one.key])
  const sellOrder = { ...dispatch, idempotency_key: two.key + '|etf|AAA|SELL' }
  const buyOrder = { ...buy, quantity: 5, status: 'filled', idempotency_key: two.key + '|etf|BBB|BUY' }
  assert.deepEqual(reconcile('paper', [sellOrder, buyOrder], [live]), [])
  const adjusted = { ...sellOrder, planned_quantity: 8 }
  assert.deepEqual(reconcile('paper', [adjusted, buyOrder], [live]).map(r => r.record.key), [two.key])
})

test('R30 a formal trimmed receipt persists its side, quantity and basket across reload', async t => {
  const { pending, reconcile, key } = await reload(t, [sell, buy])
  const receipt = { idempotency_key: key, etf_basket_id: 'mine', planned_count: 2, unknown: true, legs: [
    { symbol: 'AAA', action: 'SELL', quantity: 8, status: 'unknown', order: { idempotency_key: 'first' } },
    { symbol: 'BBB', action: 'BUY', quantity: 4, status: 'unknown', order: { idempotency_key: 'second' } },
  ] }
  assert.deepEqual(reconcile('paper', [], [receipt]), [])
  assert.deepEqual(pending()[0].etf.children.map(c => [c.symbol, c.action, c.quantity]), [['AAA', 'SELL', 8], ['BBB', 'BUY', 4]])
  const page = await import('../src/api.ts?reload-r30-trimmed-receipt')
  const state = { ...live, has_cancellable_remainder: true, has_pending_resume: true }
  const older = { ...reservation, etf_basket_id: 'older', status: 'failed', wait_code: 'unknown_reconcile' }
  const [a, b] = receipt.legs.map(({ symbol, action, quantity, order }) => ({ symbol, action, quantity, ...order, status: 'filled' }))
  const check = (orders, comps = [older]) => page.reconcilePendingUnknownOrders('paper', orders, [state], comps)
  assert.deepEqual(check([a]), [])
  assert.deepEqual(check([{ ...a, quantity: 7 }, { ...b, quantity: 5 }]), [])
  assert.deepEqual(check([a, { ...b, action: 'SELL' }]), [])
  assert.deepEqual(check([a, b], [{ ...older, etf_basket_id: 'mine' }]), [])
  assert.deepEqual(check([a, b]).map(r => r.record.key), [key])
  assert.deepEqual(page.getUnresolvedUnknownOrders(), [])
})

test('R30 the parent distinguishes an ETF-wide schedule from work on its own persisted child', async t => {
  const { pending, reconcile, key } = await reload(t, [sell])
  const leg = { symbol: 'AAA', action: 'SELL', quantity: 10, status: 'filled',
    order: { status: 'filled', idempotency_key: 'persisted', etf_basket_id: 'from-order' } }
  const receipt = { idempotency_key: key, planned_count: 1, legs: [leg],
    etf: { ...live, has_pending_resume: true, has_cancellable_remainder: true } }
  for (const flag of ['has_pending_resume', 'has_cancellable_remainder']) {
    assert.deepEqual(reconcile('paper', [], [{ ...receipt, [flag]: true }]), [])
    assert.equal(pending()[0].etf.basketId, 'from-order')
  }
  const blocked = { ...reservation, etf_basket_id: 'from-order', wait_code: 'basket_reconcile' }
  assert.deepEqual(reconcile('paper', [], [receipt], [blocked]), [])
  const other = { ...blocked, etf_basket_id: 'different' }
  assert.deepEqual(reconcile('paper', [], [receipt], [other]).map(r => r.record.key), [key])
  assert.deepEqual(pending(), [])
})
