import assert from 'node:assert/strict'
import { test } from 'node:test'
import { mockStorage } from './mockStorage.ts'
import { confirmedSpotSplit, spotBuyReserveSummary, spotPreviewAmounts, spotReceipt, spotSellNotice } from '../src/utils/spotReceipt.ts'
import { compStatusLabel, queueHintText, twSpotQueueNote, twSpotSchedule, waitCodeLabel } from '../src/utils/compStatus.ts'
import { isAmbiguousOrderError, isDefiniteRejectionError } from '../src/utils/requestErrors.ts'

const ticket = { symbol: 'TEST', action: 'BUY', quantity: 10, account: 'paper' } as const
const partial = {
  id: 'local-1', symbol: 'TEST', status: 'partially_filled', quantity: 10, filled_quantity: 3,
  notional_usd: 297, booked_fee_usd: 2, fee_usd: 44, limit_price: 100,
}
const summary = {
  executed_quantity: 3, booked_notional_usd: 297, booked_fee_usd: 2,
  remaining_quantity: 7, estimated_remaining_settlement_usd: 700.85,
}
const blocked = [{ quantity: 5, block_code: 'insufficient_cash', reason: '資金不足' }]

const twSell = { ...ticket, account: 'paper_tw', action: 'SELL', quantity: 1200 } as const
const outcomes = { canceled_shares: 0, rejected_shares: 0, blocked_shares: 0, unsent_shares: 0 }

const plan = {
  sufficient_shares: true, immediate_quantity: 1000, t1_deferred_quantity: 200,
  scheduled_open_tw: '2026-12-21 09:00',
}
const sellPayload = {
  symbol: twSell.symbol, action: 'SELL', order_type: 'MKT', tif: 'ROD', quantity: 1200,
} as const
const scheduled = {
  requested_quantity: 1200, immediate_quantity: 1000, t1_deferred_quantity: 200, wait_code: 't1_locked',
  compensation: { quantity: 200, status: 'queued', order_type: 'MKT', scheduled_open_tw: '2026-12-21 09:00' },
} as const

test('R21 a spot timeout keeps the full ticket quantity across read failures and ambiguous retries', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const keys: string[] = []
  const submit = () => submitSpotOrder({ ...sellPayload }, 'paper_tw', 'timeout', '', () => assert.fail('refresh'))
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    if (keys.length === 1) throw new DOMException('timeout', 'AbortError')
    if (keys.length === 2) return Response.json({ unknown: true, sent_quantity: 1000 })
    if (keys.length === 3) return Response.json({ detail: '交易條件不符' }, { status: 422 })
    throw new TypeError('network error')
  })
  assert.ok((await submit()).receipt.unknown)
  const [first] = getUnresolvedUnknownOrders()
  assert.equal(first.spotSharesToVerify, sellPayload.quantity)
  const reads = t.mock.method(sessionStorage, 'getItem', () => { throw new Error('storage unavailable') })
  for (let retry = 0; retry < 3; retry++) {
    assert.ok((await submit()).receipt.unknown)
    const [pending] = getUnresolvedUnknownOrders()
    assert.equal(pending.key, first.key)
    assert.equal(pending.spotSharesToVerify, sellPayload.quantity)
  }
  assert.deepEqual(keys, Array(4).fill(first.key))
  reads.mock.restore()
  const [pending] = getUnresolvedUnknownOrders()
  t.mock.method(Date, 'now', () => pending.createdAt + 16_000)
  const a = { idempotency_key: first.key + '|twleg|0', status: 'submitted', quantity: 1000 }
  const b = { idempotency_key: first.key + '|twleg|1', status: 'filled', quantity: 200 }
  for (const orders of [[a], [a, a], [a, { ...b, quantity: undefined }], [a, { ...b, status: 'pending_submit' }]]) {
    assert.deepEqual(reconcile('paper_tw', orders), [])
  }
  assert.equal(reconcile('paper_tw', [a, b]).length, 1)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R21 storage recovery persists a memory-only key and a single confirmed spot ticket clears it', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const fail = () => { throw new Error('storage blocked') }
  const reads = t.mock.method(sessionStorage, 'getItem', fail)
  const writes = t.mock.method(sessionStorage, 'setItem', fail)
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return Response.json({ unknown: true })
  })
  const submit = () => submitSpotOrder(sellPayload, 'paper_tw', 'recovery', '', () => assert.fail('refresh'))
  await submit()
  const [first] = getUnresolvedUnknownOrders()
  assert.equal(first.key, keys[0])
  reads.mock.restore()
  writes.mock.restore()
  assert.deepEqual(getUnresolvedUnknownOrders(), [first])
  assert.equal(JSON.parse(sessionStorage.getItem('gridtrader_pending_orders_v1'))[0].key, first.key)
  await submit()
  assert.deepEqual(keys, [first.key, first.key])
  const [pending] = getUnresolvedUnknownOrders()
  t.mock.method(Date, 'now', () => pending.createdAt + 16_000)
  const order = { idempotency_key: first.key, quantity: sellPayload.quantity, status: 'submitted' }
  assert.equal(reconcile('paper_tw', [order]).length, 1)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R21 stale storage cannot roll back alerts, clear or dismiss, and a writable external clear resets the tab', async t => {
  mockStorage(t)
  const { beginOrderSubmission } = await import('../src/utils/orderSubmissionGuard.ts')
  const { UNKNOWN_ORDER_EVENT, dismissUnknownOrderAlerts, getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const events: string[][] = []
  const target = new EventTarget()
  const previous = Object.getOwnPropertyDescriptor(globalThis, 'window')
  Object.defineProperty(globalThis, 'window', { configurable: true, value: target })
  t.after(() => {
    if (previous) Object.defineProperty(globalThis, 'window', previous)
    else Reflect.deleteProperty(globalThis, 'window')
  })
  const keys = () => getUnresolvedUnknownOrders().map(row => row.key)
  target.addEventListener(UNKNOWN_ORDER_EVENT, () => events.push(keys()))
  const begin = () => beginOrderSubmission('spot', 'paper', 'storage', 'spot', '買進 TEST', { spotSharesToVerify: 10 })
  const first = begin()
  const deny = () => { throw new Error('access denied') }
  const writes = t.mock.method(sessionStorage, 'setItem', deny)
  first.fail(new Error('timeout'), '待核對')
  assert.equal(getUnresolvedUnknownOrders()[0].spotSharesToVerify, 10)
  assert.equal(begin().key, first.key)
  assert.deepEqual(keys(), [first.key])
  writes.mock.restore()
  assert.deepEqual(keys(), [first.key])
  assert.equal(JSON.parse(sessionStorage.getItem('gridtrader_pending_orders_v1'))[0].unknownAlert, true)

  const blocked = t.mock.method(sessionStorage, 'setItem', deny)
  first.clear()
  assert.deepEqual(keys(), [])
  const next = begin()
  assert.notEqual(next.key, first.key)
  next.markUnknown('待核對')
  const reads = t.mock.method(sessionStorage, 'getItem', deny)
  assert.deepEqual(keys(), [next.key])
  dismissUnknownOrderAlerts()
  assert.deepEqual(keys(), [])
  reads.mock.restore()
  assert.deepEqual(keys(), [])
  blocked.mock.restore()
  assert.deepEqual(keys(), [])
  assert.deepEqual(events, [[], [first.key], [], [], [next.key], []])

  const last = begin()
  last.markUnknown('待核對')
  sessionStorage.clear()
  assert.deepEqual(keys(), [])
  assert.notEqual(begin().key, last.key)
})

test('R20 P1-08 only TW sells pin both quantities, including zeroes and the deferred trading date', () => {
  for (const immediate of [0, 1000, 1200]) {
    const preview = { ...plan, immediate_quantity: immediate, t1_deferred_quantity: 1200 - immediate }
    assert.deepEqual(confirmedSpotSplit(preview, 'SELL', true), {
      expected_immediate_shares: immediate, expected_deferred_shares: 1200 - immediate,
      ...(immediate < 1200 ? { expected_deferred_trade_date: '2026-12-21' } : {}),
    })
  }
  assert.deepEqual(confirmedSpotSplit({ ...plan, immediate_quantity: 0, t1_deferred_quantity: 0 }, 'SELL', true), {
    expected_immediate_shares: 0, expected_deferred_shares: 0,
  })
  assert.equal(confirmedSpotSplit({ ...plan, scheduled_open_tw: '', target_et_date: '2026-12-22' }, 'SELL', true)
    .expected_deferred_trade_date, '2026-12-22')
  assert.equal(confirmedSpotSplit({ ...plan, scheduled_open_tw: '次一交易日 09:00', target_et_date: '2026-12-22' }, 'SELL', true)
    .expected_deferred_trade_date, '2026-12-22')
  assert.deepEqual(confirmedSpotSplit(plan, 'BUY', true), {})
  assert.deepEqual(confirmedSpotSplit(plan, 'SELL', false), {})
  assert.deepEqual(confirmedSpotSplit({ ...plan, sufficient_shares: false }, 'SELL', true), {})
  for (const invalid of [{ immediate_quantity: undefined }, { t1_deferred_quantity: -1 }, { scheduled_open_tw: '' }]) {
    assert.equal(confirmedSpotSplit({ ...plan, ...invalid }, 'SELL', true), null)
  }
})

test('R20 P1-08 a split 409 refreshes once without resubmitting, and re-confirmation gets a new key', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const calls = []
  let refreshed = 0
  t.mock.method(globalThis, 'fetch', async (url, init) => {
    calls.push({ url, method: init.method, payload: JSON.parse(init.body), key: init.headers['X-Idempotency-Key'] })
    return calls.length === 1
      ? Response.json({ detail: '可賣股數或預約交易日已變更，尚未建立委託。' }, { status: 409 })
      : Response.json({ submitted: true })
  })
  const confirm = preview => submitSpotOrder({
    ...sellPayload, ...confirmedSpotSplit(preview, 'SELL', true),
  }, 'paper_tw', 'split', plan.scheduled_open_tw, () => { refreshed++ })
  const stale = await confirm(plan)
  assert.equal(stale.accepted, false)
  assert.equal(stale.receipt.unknown, false)
  assert.match(stale.receipt.message, /已變更.*未建立委託.*重新試算.*重新確認/)
  assert.doesNotMatch(stale.receipt.message, /不明|切勿重複送單|409/)
  assert.equal(refreshed, 1)
  assert.equal(calls.length, 1)
  assert.match(calls[0].url, /\/api\/spot\/order$/)
  assert.equal(calls[0].method, 'POST')
  assert.deepEqual(calls[0].payload, {
    ...sellPayload, expected_immediate_shares: 1000, expected_deferred_shares: 200, expected_deferred_trade_date: '2026-12-21',
  })
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  const retry = await confirm({ ...plan, immediate_quantity: 1200, t1_deferred_quantity: 0 })
  assert.ok(retry.accepted)
  assert.equal(calls.length, 2)
  assert.equal(refreshed, 1)
  assert.notEqual(calls[0].key, calls[1].key)
  assert.deepEqual(calls[1].payload, { ...sellPayload, expected_immediate_shares: 1200, expected_deferred_shares: 0 })
})

test('R19-10 processing, unknown and a later split conflict cannot settle the earlier attempt', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const headers = [{ 'X-Idempotency-State': 'processing' }, { 'X-Order-Outcome': 'unknown' }, {}]
  const keys = new Set()
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.add(init.headers['X-Idempotency-Key'])
    return Response.json({ code: 'split_plan_changed', detail: '拆單計畫已變更' }, { status: 409, headers: headers.shift() })
  })
  let refreshes = 0
  for (let attempt = 0; attempt < 3; attempt++) {
    const { receipt } = await submitSpotOrder({ ...sellPayload, ...confirmedSpotSplit(plan, 'SELL', true) },
      'paper_tw', 'pending', '', () => { refreshes++ })
    assert.equal(receipt.unknown, true)
    assert.doesNotMatch(receipt.message, /未建立委託|重新試算/)
    assert.equal(refreshes, 0)
    assert.equal(getUnresolvedUnknownOrders().length, 1)
    assert.equal(keys.size, 1)
  }
})

test('R19-09 and R19-10 zero shares reach the wire and only explicit drift refreshes the plan', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const calls = []
  const conflicts = [
    { code: 'split_plan_changed', detail: '請重新確認' }, { detail: '拆單計畫已變更' }, { detail: 'Split plan changed' },
  ]
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    calls.push({ body: JSON.parse(init.body), key: init.headers['X-Idempotency-Key'] })
    return Response.json(conflicts.shift(), { status: 409 })
  })
  let refreshes = 0
  for (const deferred of [0, 1200, 1200]) {
    const split = confirmedSpotSplit({ ...plan, immediate_quantity: 0, t1_deferred_quantity: deferred }, 'SELL', true)
    const { receipt, accepted } = await submitSpotOrder({ ...sellPayload, ...split },
      'paper_tw', 'zeros', '', () => { refreshes++ })
    assert.deepEqual(calls.at(-1).body, {
      ...sellPayload, expected_immediate_shares: 0, expected_deferred_shares: deferred,
      ...(deferred ? { expected_deferred_trade_date: '2026-12-21' } : {}),
    })
    assert.ok(!accepted && !receipt.unknown)
    assert.match(receipt.message, /拆單計畫已變更.*重新試算/)
  }
  assert.equal(refreshes, 3)
  assert.equal(calls.length, 3)
  assert.equal(new Set(calls.map(call => call.key)).size, 3)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R19-10 generic, processing or compensated conflicts leave the original TW sale unresolved', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders, getOrCreatePendingOrderKey } = await import('../src/api.ts')
  let body
  t.mock.method(globalThis, 'fetch', async () => Response.json(body, { status: 409 }))
  const payload = { ...sellPayload, ...confirmedSpotSplit(plan, 'SELL', true) }
  const drift = { code: 'split_plan_changed' }
  for (body of [
    { detail: '委託狀態已變更' }, { code: 'other_conflict', detail: '請檢查委託' }, {},
    { detail: '相同請求（X-Idempotency-Key）仍在處理中，請先檢查歷史委託紀錄，切勿重複送單' },
    { ...drift, idempotency_state: 'processing' }, { ...drift, unknown: true }, { ...drift, ...scheduled },
    { ...drift, detail: '委託可能已送出' }, { ...drift, detail: 'timeout' },
  ]) {
    const sig = 'conflict-' + getUnresolvedUnknownOrders().length
    const keyFor = () => getOrCreatePendingOrderKey('spot', 'paper_tw', sig, 'spot', '賣出 TEST')
    const key = keyFor()
    const { receipt, accepted } = await submitSpotOrder(payload, 'paper_tw', sig, '', () => assert.fail('refresh'))
    assert.ok(!accepted && receipt.unknown)
    assert.match(receipt.message, /結果不明.*切勿重複送單/)
    assert.doesNotMatch(receipt.message, /未建立委託|未送出|重新試算/)
    if (body.compensation) assert.match(receipt.message, /200 股 已預約/)
    assert.equal(keyFor(), key)
    assert.equal(getUnresolvedUnknownOrders().at(-1)?.key, key)
  }
})

test('R19-15 a full write queue retires a fresh attempt but cannot clear a previous unknown', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getOrCreatePendingOrderKey, getUnresolvedUnknownOrders, markPendingOrderUnknown } = await import('../src/api.ts')
  const keyFor = () => getOrCreatePendingOrderKey('spot', 'paper_tw', 'busy', 'spot', '賣出 TEST')
  const submit = () => submitSpotOrder(sellPayload, 'paper_tw', 'busy', '', () => assert.fail('refresh'))
  const calls = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    calls.push(init.headers['X-Idempotency-Key'])
    if (calls.length === 3) return Response.json({ ...scheduled, definitely_unsent: true }, { status: 503 })
    return Response.json({ detail: '繁忙', definitely_unsent: true }, { status: 503, headers: { 'retry-after': '1' } })
  })
  const fresh = keyFor()
  const { accepted, receipt } = await submit()
  assert.ok(!accepted && !receipt.unknown && receipt.definitelyUnsent)
  assert.match(receipt.message, /寫入佇列忙碌，此筆委託確定未送出，請稍後再試/)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  const prior = keyFor()
  assert.notEqual(prior, fresh)
  markPendingOrderUnknown('spot', 'paper_tw', 'busy', '賣出 TEST', '待核對', prior, 600)
  const before = getUnresolvedUnknownOrders()
  const retry = await submit()
  assert.ok(!retry.accepted && retry.receipt.unknown)
  assert.equal(retry.receipt.message, '寫入佇列忙碌，本次重試確定未送出。前次委託結果不明，請先檢查歷史委託，切勿重複送單。')
  assert.match(retry.receipt.message, /本次重試.*前次委託結果不明.*切勿重複送單/)
  assert.doesNotMatch(retry.receipt.message, /稍後再試/)
  assert.deepEqual(getUnresolvedUnknownOrders(), before)
  assert.equal(keyFor(), prior)
  assert.deepEqual(calls, [fresh, prior])
  const saved = await submit()
  assert.match(saved.receipt.message, /即時委託 1,000 股 確定未送至券商[\s\S]*200 股 已預約賣出[\s\S]*前次委託結果不明/)
  assert.deepEqual(getUnresolvedUnknownOrders(), before)
  assert.equal(keyFor(), prior)
})

test('R20-05 only a same-key rejection can resolve an unknown spot retry after a validation error', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const submit = () => submitSpotOrder(sellPayload, 'paper_tw', 'retry', '', () => assert.fail('refresh'))
  const keys: string[] = []
  let response = Response.json({ unknown: true })
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return response
  })
  assert.ok((await submit()).receipt.unknown)
  const before = getUnresolvedUnknownOrders()
  response = Response.json({ detail: '交易條件不符' }, { status: 422 })
  assert.match((await submit()).receipt.message, /前次委託結果不明.*切勿重複送單/)
  assert.deepEqual(getUnresolvedUnknownOrders(), before)
  response = Response.json({ detail: '先前同識別碼委託已遭券商拒單，請核對。' }, { status: 400 })
  const { accepted, receipt } = await submit()
  assert.ok(!accepted && !receipt.unknown)
  assert.match(receipt.message, /先前同識別碼委託已遭券商拒單/)
  assert.deepEqual(keys, [before[0].key, before[0].key, before[0].key])
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R19-19 TW buy preview and confirmation separate fill debit, pre-buffer reserve and available cash', () => {
  const preview = {
    fees: { net_settlement_usd: 50014 }, buy_cash_reserve_usd: 50071, effective_required_usd: 50120,
    effective_free_cash_usd: 50050, broker_cash_usd: 80000, remaining_cash_after_usd: -70, sufficient_funds: false,
  }
  const summary = spotBuyReserveSummary(preview, 'BUY', 'TWD')
  assert.deepEqual(summary.rows, [
    ['預估成交實扣（依設定折數）', 'NT$50,014'],
    ['風控交割預留（含法定最低費）', 'NT$50,071'],
    ['目前可用餘額', 'NT$50,050'],
  ])
  assert.equal(summary.text, '預估成交實扣（依設定折數）：NT$50,014\n風控交割預留（含法定最低費）：NT$50,071\n目前可用餘額：NT$50,050')
  const fallback = { ...preview, buy_cash_reserve_usd: undefined, effective_free_cash_usd: 0 }
  assert.match(spotBuyReserveSummary(fallback, 'BUY', 'TWD').text, /風控交割預留.*NT\$50,120\n目前可用餘額：NT\$0$/)
  const funded = { ...preview, sufficient_funds: true, effective_free_cash_usd: 75000 }
  assert.match(spotBuyReserveSummary(funded, 'BUY', 'TWD').text, /目前可用餘額：NT\$75,000$/)
  for (const buy_cash_reserve_usd of [0, 50013, 50014]) {
    assert.equal(spotBuyReserveSummary({ ...preview, buy_cash_reserve_usd }, 'BUY', 'TWD'), null)
  }
  assert.equal(spotBuyReserveSummary(preview, 'SELL', 'TWD'), null)
  assert.equal(spotBuyReserveSummary(preview, 'BUY', 'USD'), null)
})

test('R20 P2-04 tiny sells show a single signed payment and loss in the fee preview and confirmation', () => {
  const preview = { fees: { gross_order_value_usd: 2, total_fees_usd: 4, net_settlement_usd: -2 }, estimated_realized_pnl_usd: -4 }
  assert.deepEqual(spotPreviewAmounts(preview, 'SELL', 'TWD'), {
    payable: true, label: '應付', net: '-NT$2.00', pnl: '-NT$4.00',
  })
  assert.deepEqual(spotPreviewAmounts(preview, 'SELL', 'USD'), {
    payable: true, label: '應付', net: '-$2.00', pnl: '-$4.00',
  })
  for (const [ccy, unit] of [['USD', '$'], ['TWD', 'NT$']]) {
    const loss = { fees: { net_settlement_usd: 1.25 }, estimated_realized_pnl_usd: -0.03 }
    assert.deepEqual(spotPreviewAmounts(loss, 'SELL', ccy), {
      payable: false, label: '實拿', net: '+' + unit + '1.25', pnl: '-' + unit + '0.03',
    })
    const payment = { fees: { net_settlement_usd: -0.01 }, estimated_realized_pnl_usd: -0.02 }
    assert.deepEqual(spotPreviewAmounts(payment, 'SELL', ccy), {
      payable: true, label: '應付', net: '-' + unit + '0.01', pnl: '-' + unit + '0.02',
    })
  }
  const gain = { fees: { net_settlement_usd: 1.25 }, estimated_realized_pnl_usd: 0.25 }
  assert.deepEqual(spotPreviewAmounts(gain, 'SELL', 'TWD'), {
    payable: false, label: '實拿', net: '+NT$1.25', pnl: '+NT$0.25',
  })
  assert.deepEqual(spotPreviewAmounts(gain, 'BUY', 'USD'), { payable: true, label: '實扣', net: '-$1.25', pnl: null })
  const booked = spotReceipt({ filled: true, order: {
    status: 'filled', quantity: 1, filled_quantity: 1, notional_usd: 2, booked_fee_usd: 4,
  } }, { ...twSell, quantity: 1 })
  assert.match(booked.message, /應付 NT\$2\.00/)
  assert.doesNotMatch(booked.message, /實拿|\+-/)
  const working = spotReceipt({ execution_summary: { ...summary, estimated_remaining_settlement_usd: -2 } }, twSell)
  assert.match(working.message, /預估交割應付 NT\$2\.00/)
})

test('R19-16 TW holiday deferrals agree across the banner, preview, queue and deferred receipt', () => {
  for (const [order_type, time] of [['MKT', '09:00'], ['LMT', '08:30']] as const) {
    const day = '2026-12-28'
    const when = day + ' ' + time
    const holiday = { target_et_date: day, order_type, tif: 'ROD', wait_code: 'market_closed' }
    assert.equal(twSpotSchedule(holiday), when)
    assert.equal(compStatusLabel('queued', twSpotSchedule(holiday), { holiday: true }), '休市順延至 ' + when)
    assert.equal(twSpotSchedule({ ...holiday, scheduled_open_tw: day }), when)
    const note = '遇假日順延至次一交易日 08:30 送出'
    assert.equal(twSpotQueueNote(note, when), '遇假日順延至次一交易日 ' + time + ' 送出')
    assert.ok(queueHintText(holiday, '今日 08:30', 'TW').includes(when))
    const preview = { ...plan, scheduled_open_tw: day + ' 08:30' }
    const split = confirmedSpotSplit(preview, 'SELL', true)
    const ticket = { ...twSell, ...split, order_type }
    const comp = { ...holiday, scheduled_open_tw: preview.scheduled_open_tw }
    for (const text of [
      spotSellNotice(preview, 1200, true, order_type, 'ROD'),
      queueHintText(comp, '', 'TW'),
      spotReceipt({ queued: true, compensation: comp }, ticket).message,
      spotReceipt({ ...scheduled, compensation: { quantity: 200 } }, ticket).message,
    ]) {
      assert.ok(text.includes(when), text)
      if (order_type === 'MKT') assert.doesNotMatch(text, /08:30|掛出 ROD/)
    }
  }
  assert.match(queueHintText({ wait_code: 'preopen_wait' }, '明日 08:30', 'TW'), /明日 09:00/)
  assert.equal(twSpotQueueNote('08:30 券商回報', '明日 09:00'), '08:30 券商回報')
  const reason = '08:30 收到券商休市通知，順延至 2026-12-28 08:30'
  assert.equal(twSpotQueueNote(reason, '2026-12-28 09:00'), '08:30 收到券商休市通知，順延至 2026-12-28 09:00')
})

test('R20 P2-12 the explicit schedule wins and TW fallback uses limit ROD at 08:30 or market at 09:00', () => {
  const dated = { ...plan, scheduled_open_tw: '', target_et_date: '2026-12-22' }
  for (const [kind, time] of [['LMT', '08:30'], ['MKT', '09:00']] as const) {
    const when = '2026-12-22 ' + time
    assert.equal(twSpotSchedule(null, kind, 'ROD', '2026-12-22 08:30'), when)
    assert.ok(spotSellNotice(dated, 1200, true, kind, 'ROD').includes(when))
    const comp = { quantity: 200, target_et_date: dated.target_et_date, order_type: kind }
    assert.ok(spotReceipt({ ...scheduled, compensation: comp }, twSell).message.includes(when))
    const queued = spotReceipt({ queued: true, compensation: { target_et_date: dated.target_et_date } },
      { ...twSell, order_type: kind, nextOpen: '今日 08:30' })
    assert.ok(queued.message.includes(when))
    if (kind === 'MKT') assert.doesNotMatch(queued.message, /08:30|掛出 ROD/)
  }
  assert.equal(twSpotSchedule(null, 'LMT', 'IOC'), '次一交易日 09:00')
  assert.match(spotSellNotice(plan, 1200, true, 'LMT'), /2026-12-21 09:00/)
  assert.match(spotReceipt(scheduled, { ...twSell, order_type: 'LMT' }).message, /2026-12-21 09:00/)
  assert.match(spotReceipt({ ...scheduled, compensation: { cap_mode: 'best_open' } }, twSell).message, /次一交易日 09:00/)
  assert.match(waitCodeLabel('t1_locked', 'TW', 'best_open'), /次一交易日 09:00/)
  for (const wait_code of ['t1_locked', 'market_closed', 'preopen_wait']) {
    const hint = queueHintText({ wait_code, scheduled_open_tw: '2026-12-22 09:05', order_type: 'MKT' }, '', 'TW')
    assert.match(hint, /2026-12-22 09:05/)
    assert.doesNotMatch(hint, /08:30|09:00/)
  }
})

test('R20 P2-05/P2-07 pre-dispatch blocks retire the key and preserve a saved split despite queued=true', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders, getOrCreatePendingOrderKey } = await import('../src/api.ts')
  let response: Response
  let sentKey: string
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    sentKey = init.headers['X-Idempotency-Key']
    return response
  })
  for (const status of [400, 503]) {
    for (const saved of [true, false]) {
      const quantity = saved ? 1000 : 1200
      const sig = 'block-' + status + saved
      response = Response.json({
        ...(saved ? scheduled : {}), queued: saved, definitely_unsent: true, submitted: false, unknown: false,
        sent_quantity: 0, failed_quantity: quantity, detail: '券商連線逾時，未能送出。',
        blocked: [{ quantity, reason: '券商連線逾時，未能送出。' }],
        execution_summary: { ...outcomes, executed_quantity: 0, remaining_quantity: 0, blocked_shares: quantity,
          booked_notional_usd: 0, booked_fee_usd: 0, estimated_remaining_settlement_usd: 0 },
      }, { status })
      const { accepted, receipt } = await submitSpotOrder(sellPayload, 'paper_tw', sig, '', () => assert.fail('unexpected refresh'))
      assert.ok(!accepted && receipt.detailed && receipt.definitelyUnsent && !receipt.unknown)
      assert.match(receipt.message, saved ? /即時委託 1,000 股 確定未送至券商/ : /即時委託 1,200 股 確定未送至券商/)
      assert.match(receipt.message, /券商連線逾時/)
      assert.doesNotMatch(receipt.message, /結果不明|切勿重複送單|待確認|已立即送出|全數預約|\$0\.00/)
      if (saved) assert.match(receipt.message, /200 股 已預約賣出.*2026-12-21 09:00.*勿重複預約/)
      else assert.doesNotMatch(receipt.message, /預約/)
      assert.deepEqual(getUnresolvedUnknownOrders(), [])
      assert.notEqual(getOrCreatePendingOrderKey('spot', 'paper_tw', sig, 'spot', '賣出 TEST'), sentKey)
    }
  }
})

test('R20 P2-05 unknown immediate shares and missing estimates survive HTTP 400, 409 and 504 with the saved reservation', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders, getOrCreatePendingOrderKey } = await import('../src/api.ts')
  let response: Response
  t.mock.method(globalThis, 'fetch', async () => response)
  for (const status of [400, 409, 504]) {
    const sig = 'pending-' + status
    const keyFor = () => getOrCreatePendingOrderKey('spot', 'paper_tw', sig, 'spot', '賣出 TEST')
    const key = keyFor()
    response = Response.json({
      ...scheduled, sent_quantity: 600, failed_quantity: 400, detail: '請核對委託',
      execution_summary: { ...summary, ...outcomes, executed_quantity: 100, remaining_quantity: 500,
        unknown_shares: 400, estimate_unavailable: true, estimated_remaining_settlement_usd: 0 },
    }, { status, headers: status === 400 ? {} : { 'X-Order-Outcome': 'unknown' } })
    const { receipt, accepted } = await submitSpotOrder(
      { ...sellPayload, ...confirmedSpotSplit(plan, 'SELL', true) }, 'paper_tw', sig, '', () => assert.fail('unexpected refresh'))
    assert.ok(!accepted && receipt.unknown && receipt.detailed)
    assert.match(receipt.message, /其中已送出 600 股[\s\S]*已成交 100 股.*NT\$297\.00.*手續費 NT\$2\.00/)
    assert.match(receipt.message, /剩餘委託 500 股.*待券商確認[\s\S]*待確認 400 股/)
    assert.equal(receipt.message.match(/400 股/g)?.length, 1)
    assert.match(receipt.message, /200 股 已預約賣出.*2026-12-21 09:00.*勿重複預約[\s\S]*即時委託結果不明.*切勿重複送單/)
    assert.doesNotMatch(receipt.message, /未送出|未送至|\$0\.00|08:30|重新試算/)
    assert.equal(keyFor(), key)
    assert.equal(getUnresolvedUnknownOrders().find(row => row.sig === sig)?.reason, receipt.message)
  }
})

test('R20 P2-05 a known child cannot clear missing immediate shares, and reconciliation excludes saved and blocked shares', async t => {
  mockStorage(t)
  const { submitSpotOrder } = await import('../src/utils/spotSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders } = await import('../src/api.ts')
  t.mock.method(globalThis, 'fetch', async () => Response.json({
    ...scheduled, sent_quantity: 600, failed_quantity: 400,
    execution_summary: { ...summary, ...outcomes, executed_quantity: 100, remaining_quantity: 500,
      unknown_shares: 300, blocked_shares: 50, unsent_shares: 50 },
  }, { status: 504, headers: { 'X-Order-Outcome': 'unknown' } }))
  const { receipt } = await submitSpotOrder(sellPayload, 'paper_tw', 'gap', '', () => assert.fail('unexpected refresh'))
  assert.match(receipt.message, /送單前攔截 50 股[\s\S]*尚未送出 50 股[\s\S]*待確認 300 股/)
  const [pending] = getUnresolvedUnknownOrders()
  assert.equal(pending.spotSharesToVerify, sellPayload.quantity)
  assert.equal(pending.spotSharesOutsideOrders, 300)
  t.mock.method(Date, 'now', () => pending.createdAt + 16_000)
  const first = { idempotency_key: pending.key + '|twleg|0', status: 'partially_filled', quantity: 600 }
  const last = { idempotency_key: pending.key + '|twleg|1', status: 'unknown', quantity: 300 }
  for (const rows of [[first], [first, first], [first, last]]) {
    assert.equal(reconcileUnknownOrderAlertsWithOrders('paper_tw', rows).length, 0)
  }
  assert.equal(reconcileUnknownOrderAlertsWithOrders('paper_tw', [first, { ...last, status: 'submitted' }]).length, 1)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R20 P2-05 a missing estimate alone does not imply unresolved shares or a zero settlement', () => {
  const receipt = spotReceipt({
    submitted: true, sent_quantity: 10, execution_summary: {
      ...outcomes, executed_quantity: 0, booked_notional_usd: 0, booked_fee_usd: 0,
      remaining_quantity: 10, estimated_remaining_settlement_usd: 0, estimate_unavailable: true,
    },
  }, ticket)
  assert.ok(!receipt.unknown && receipt.detailed)
  assert.match(receipt.message, /剩餘委託 10 股.*預估交割金額待券商確認/)
  assert.doesNotMatch(receipt.message, /\$0\.00|結果不明/)
  const sparse = spotReceipt({ definitely_unsent: true, compensation: scheduled.compensation }, twSell)
  assert.match(sparse.message, /1,000 股 確定未送至券商[\s\S]*200 股 已預約.*09:00/)
})

test('R19 M06 filled round lot plus partial odd lot distinguishes 150 cancelled shares from unsent shares', () => {
  const first = { ...partial, quantity: 1000, filled_quantity: 1000, status: 'filled' }
  const second = { ...partial, quantity: 200, filled_quantity: 50, status: 'cancelled' }
  const split = {
    order: first, split_orders: [first, second], sent_quantity: 1050, failed_quantity: 150,
    partial_failure: true, requested_quantity: 1200, filled_quantity: 1050,
  }
  const receipt = spotReceipt({
    ...split, execution_summary: {
      ...outcomes, canceled_shares: 150, executed_quantity: 1050, remaining_quantity: 0,
      booked_notional_usd: 10500, booked_fee_usd: 10, estimated_remaining_settlement_usd: 0,
    },
  }, twSell)
  assert.ok(receipt.detailed && !receipt.unknown)
  assert.match(receipt.message, /已成交 1,050 股.*NT\$10,500\.00[\s\S]*剩餘委託 0 股[\s\S]*已撤銷 150 股/)
  assert.equal(receipt.message.match(/150 股/g)?.length, 1)
  assert.doesNotMatch(receipt.message, /未送出|拒單|攔截|實拿/)
  const legacy = spotReceipt(split, twSell)
  assert.match(legacy.message, /150 股未成交，已撤銷/)
  assert.doesNotMatch(legacy.message, /未送出/)
  const rejected = spotReceipt({
    ...split, split_orders: [first, { ...second, reject_category: 'price_limit' }],
  }, twSell)
  assert.match(rejected.message, /150 股遭拒單/)
  assert.doesNotMatch(rejected.message, /未送出|撤銷|price_limit/)
})

test('R19 M06 each outcome has one count independent of flags, leg details and pending broker results', () => {
  const result = {
    requested_quantity: 27, sent_quantity: 10, blocked,
    split_orders: [partial, { status: 'rejected', quantity: 4, filled_quantity: 0 }],
    execution_summary: { ...summary, canceled_shares: 2, rejected_shares: 4, blocked_shares: 5, unsent_shares: 6 },
  }
  const { message } = spotReceipt(result, ticket)
  assert.match(message, /剩餘委託 7 股.*\$700\.85/)
  for (const part of ['已撤銷 2 股', '遭拒單 4 股', '送單前攔截 5 股', '尚未送出 6 股']) {
    assert.ok(message.includes(part))
    assert.equal(message.split(part).length, 2)
  }
  assert.doesNotMatch(message, /17 股|遭攔截，未送出|4 股遭拒單|insufficient_cash/)
  assert.match(message, /送單前攔截 5 股。資金不足/)
  const pending = spotReceipt({ ...result, requested_quantity: 30, unknown: true, failed_quantity: 20 }, ticket)
  assert.match(pending.message, /尚未送出 6 股[\s\S]*3 股送出結果待確認[\s\S]*自動核對.*切勿重複送單/)
  assert.doesNotMatch(pending.message, /9 股|20 股/)
})

test('R19 M12 sell preview respects the exact quantities and date, with a fallback only for older previews', () => {
  const preview = { sufficient_shares: true, t1_deferred_quantity: 200 }
  const message = spotSellNotice({ ...preview, immediate_quantity: 800, scheduled_open_tw: '2026-12-21 08:30' }, 1200, true)
  assert.match(message, /立即送出 800 股.*200 股.*2026-12-21 08:30.*自動送出/)
  assert.doesNotMatch(message, /1,000|t1_|次一交易日/)
  assert.match(spotSellNotice(preview, 1200, true), /立即送出 1,000 股.*200 股.*次一交易日 08:30/)
  assert.equal(spotSellNotice(preview, 1200, false), '')
  assert.equal(spotSellNotice({ sufficient_shares: true }, 1200, true), '')
  assert.match(spotSellNotice({ ...preview, immediate_quantity: 0 }, 200, true), /立即送出 0 股.*200 股/)
})

test('R19 M12 insufficient shares take precedence over split scheduling and hide technical fields', () => {
  for (const reason of ['今日買進股數不可排入 IOC／FOK，請改用 ROD。', '扣除在途委託後僅可賣 50 股', null]) {
    const message = spotSellNotice({
      sufficient_shares: false, t1_deferred_quantity: 200,
      insufficient_shares_reason: reason && `t1_deferred_quantity ${reason}`,
    }, 1200, true)
    assert.ok(message.includes(reason ?? '可賣股數不足'))
    assert.match(message, /無法送單.*不會自動排程.*請/)
    assert.doesNotMatch(message, /立即送出|08:30|t1_deferred_quantity/)
  }
})

test('R19 M12 sell receipts separate immediate bookings and working shares from the scheduled quantity', () => {
  const result = {
    requested_quantity: 1200, immediate_quantity: 1000, t1_deferred_quantity: 200,
    compensation: { quantity: 200, target_et_date: '2026-12-18', scheduled_open_tw: '2026-12-21 08:30' },
    wait_code: 't1_locked', submitted: true,
  }
  const receipt = spotReceipt(result, twSell)
  assert.ok(receipt.detailed && !receipt.unknown)
  assert.match(receipt.message, /賣出 1,200 股[\s\S]*已立即送出 1,000 股[\s\S]*200 股 已預約.*2026-12-21 08:30.*自動送出/)
  assert.doesNotMatch(receipt.message, /2026-12-18|未送出|已成交|t1_locked/)
  const booked = spotReceipt({
    ...result, sent_quantity: 1000, filled_quantity: 300,
    execution_summary: { ...summary, ...outcomes, executed_quantity: 300, remaining_quantity: 700 },
  }, twSell)
  assert.match(booked.message, /已成交 300 股[\s\S]*剩餘委託 700 股[\s\S]*200 股 已預約/)
  assert.doesNotMatch(booked.message, /未送出|900 股|實拿/)
  const interrupted = spotReceipt({
    ...result, submitted: false, queued: true,
    execution_summary: { ...summary, ...outcomes, executed_quantity: 0, remaining_quantity: 0, unsent_shares: 1000 },
  }, twSell)
  assert.match(interrupted.message, /尚未送出 1,000 股[\s\S]*200 股 已預約/)
  assert.doesNotMatch(interrupted.message, /已立即送出|已送出|全數預約/)
})

test('R19 M12 fully deferred receipts use the reservation date, then the next trading day fallback', () => {
  for (const [fields, when] of [
    [{ immediate_quantity: 0, t1_deferred_quantity: 1200, wait_code: 't1_locked',
      compensation: { scheduled_open_tw: '2026-12-21 08:30' } }, '2026-12-21 08:30'],
    [{ compensation: { wait_code: 't1_locked', quantity: 1200, target_et_date: '2026-12-22' } }, '2026-12-22 08:30'],
    [{ wait_code: 't1_locked' }, '次一交易日 08:30'],
  ] as const) {
    const { message, detailed } = spotReceipt({ ...fields, queued: true }, { ...twSell, nextOpen: '今日開盤' })
    assert.ok(detailed && message.includes(when))
    assert.match(message, /全數預約[\s\S]*1,200 股 已預約賣出.*自動送出.*勿重複/)
    assert.doesNotMatch(message, /已立即送出|已送出|未送出|已成交|今日開盤|t1_/)
  }
})

test('R19 M12 a replay of a completed or cancelled reservation does not promise a future submission', () => {
  for (const [status, outcome] of [['executed', '已送出'], ['cancelled_user', '已不在預約佇列']]) {
    const { message } = spotReceipt({
      queued: true, wait_code: 't1_locked', immediate_quantity: 0,
      compensation: { status, quantity: 1200, scheduled_open_tw: '2026-12-21 08:30' },
    }, twSell)
    assert.ok(message.includes(outcome))
    assert.doesNotMatch(message, /全數預約|自動送出|08:30|t1_locked|cancelled_user/)
  }
})

test('R18 P2-10 one partial fill and a replay with one surviving split leg separate bookings, working shares and blocks', () => {
  for (const split of [false, true]) {
    const requested = split ? 15 : 10
    const receipt = spotReceipt({
      submitted: true, sent_quantity: 10, requested_quantity: requested, partial_failure: split,
      split_legs_count: 1, order: partial, split_orders: [partial], execution_summary: summary,
      failed_quantity: split ? 5 : 0, blocked: split ? blocked : [], message: split ? '資金不足' : undefined,
    }, { ...ticket, quantity: requested })
    assert.equal(receipt.detailed, true)
    assert.equal(receipt.unknown, false)
    assert.match(receipt.message, /已送出 10 股/)
    assert.match(receipt.message, /已成交 3 股，已入帳本金 \$297\.00，已入帳手續費 \$2\.00。/)
    assert.match(receipt.message, /\n剩餘委託 7 股，預估交割應付 \$700\.85/)
    assert.doesNotMatch(receipt.message, /已成交 0|等待交易所|待模擬撮合|實扣|44\.00|insufficient_cash/)
    if (split) assert.match(receipt.message, /5 股遭攔截.*未送出.*資金不足/)
    else assert.doesNotMatch(receipt.message, /攔截|未送出/)
  }
})

test('R18 P2-10 a partial response without a summary uses actual leg bookings and never substitutes a whole-order estimate', () => {
  const note = '剩餘 7 股預估交割應付 $700.85'
  for (const result of [
    { order: { ...partial, note } },
    { order: { ...partial, note, filled_quantity: undefined }, filled_quantity: 3 },
  ]) {
    const { message } = spotReceipt({ ...result, submitted: true }, ticket)
    assert.match(message, /已成交 3 股.*本金 \$297\.00.*手續費 \$2\.00/)
    assert.match(message, /剩餘委託 7 股/)
    assert.ok(message.includes(note))
    assert.doesNotMatch(message, /實扣|待模擬撮合|等待交易所|44\.00|已成交 0/)
  }
  const incomplete = spotReceipt({ filled_quantity: 3, sent_quantity: 10, submitted: true }, ticket)
  assert.match(incomplete.message, /已成交 3 股.*本金 待核對.*手續費 待核對/)
  assert.match(incomplete.message, /剩餘委託 7 股.*預估交割應付 待核對/)
  assert.doesNotMatch(incomplete.message, /\$0|已成交 0|等待交易所/)
})

test('R18 P2-10 split bookings exclude unfilled reservations, respect zero fees and do not double count the first leg', () => {
  const first = { ...partial, status: 'filled', quantity: 3, booked_fee_usd: 0 }
  const second = { ...partial, id: 'local-2', quantity: 5, filled_quantity: 2, notional_usd: 198.25, booked_fee_usd: 0 }
  const last = { ...partial, id: 'local-3', status: 'submitted', quantity: 2, filled_quantity: 0, notional_usd: 200 }
  const receipt = spotReceipt({
    order: first, split_orders: [first, second, last], split_legs_count: 3, sent_quantity: 10, submitted: true,
  }, { ...ticket, account: 'paper_tw', action: 'SELL' })
  assert.match(receipt.message, /拆為 3 筆/)
  assert.match(receipt.message, /已成交 5 股.*本金 NT\$495\.25.*手續費 NT\$0\.00/)
  assert.match(receipt.message, /剩餘委託 5 股.*預估交割應收 待核對/)
  assert.doesNotMatch(receipt.message, /實拿|待模擬撮合|已成交 0/)
  const missingLeg = spotReceipt({ order: first, split_legs_count: 2, filled_quantity: 5, sent_quantity: 10 }, ticket)
  assert.match(missingLeg.message, /已成交 5 股.*本金 待核對/)
})

test('R18 P2-10 an independent block, partial failure or immediate cancellation cannot hide the remainder', () => {
  const sent = { requested_quantity: 15, sent_quantity: 10, split_legs_count: 1, execution_summary: summary }
  const blockedOnly = spotReceipt({ ...sent, blocked }, ticket)
  assert.match(blockedOnly.message, /已成交 3 股[\s\S]*剩餘委託 7 股[\s\S]*5 股遭攔截.*資金不足/)
  const unsent = spotReceipt({ ...sent, partial_failure: true, message: '後續委託未完成' }, ticket)
  assert.match(unsent.message, /已成交 3 股[\s\S]*5 股委託未送出.*\n後續委託未完成/)
  const none = spotReceipt({ sent_quantity: 0, blocked: [{ quantity: 10, reason: '連線尚未恢復' }] }, ticket)
  assert.match(none.message, /10 股遭攔截.*未送出.*連線尚未恢復/)
  assert.doesNotMatch(none.message, /已送出|已成交|已掛出/)
  const cancelled = spotReceipt({
    order: { ...partial, status: 'cancelled' }, sent_quantity: 3, failed_quantity: 7, partial_failure: true,
    execution_summary: { ...summary, remaining_quantity: 0, estimated_remaining_settlement_usd: 0 },
  }, ticket)
  assert.match(cancelled.message, /已成交 3 股[\s\S]*剩餘委託 0 股.*\$0\.00[\s\S]*7 股未成交，已撤銷/)
  assert.doesNotMatch(cancelled.message, /待撮合|等待成交|剩餘委託 7 股/)
})

test('R18 P2-10 confirmed working legs and rejected or blocked shares appear once even before any booking', () => {
  const working = { ...partial, status: 'submitted', quantity: 10, filled_quantity: 0, notional_usd: 1000 }
  const rejected = { ...partial, status: 'rejected', quantity: 2, filled_quantity: 0, note: '超出價格範圍' }
  const { message } = spotReceipt({
    order: working, split_orders: [working, rejected], requested_quantity: 17, sent_quantity: 10,
    partial_failure: true, failed_quantity: 7, blocked,
    execution_summary: {
      executed_quantity: 0, booked_notional_usd: 0, booked_fee_usd: 0,
      remaining_quantity: 10, estimated_remaining_settlement_usd: 1002,
    },
  }, ticket)
  assert.match(message, /尚無成交紀錄.*本金 \$0\.00.*手續費 \$0\.00/)
  assert.match(message, /剩餘委託 10 股.*應付 \$1,002\.00/)
  assert.match(message, /5 股遭攔截.*資金不足/)
  assert.match(message, /2 股遭拒單.*超出價格範圍/)
  assert.doesNotMatch(message, /7 股委託未送出|實扣/)
})

test('R18 P2-10 HTTP 400 unknown retains the execution summary and a pending key through reconciliation', async t => {
  mockStorage(t)
  const { api, getOrCreatePendingOrderKey, markPendingOrderUnknown, getUnresolvedUnknownOrders,
    reconcileUnknownOrderAlertsWithOrders } = await import('../src/api.ts')
  const keyFor = () => getOrCreatePendingOrderKey('spot', 'paper', 'split-test', 'spot', '買進 TEST')
  const key = keyFor()
  const body = {
    order: partial, split_orders: [partial, { status: 'unknown', quantity: 5 }], split_legs_count: 2,
    execution_summary: summary, unknown: true, partial_failure: true, sent_quantity: 10, failed_quantity: 5,
    detail: '尚有委託結果不明', requested_quantity: 15,
  }
  t.mock.method(globalThis, 'fetch', async () =>
    Response.json(body, { status: 400, headers: { 'X-Order-Outcome': 'unknown' } }))
  await assert.rejects(api.placeSpotOrder({
    symbol: ticket.symbol, action: ticket.action, quantity: 15, order_type: 'LMT', limit_price: 100, tif: 'DAY',
  }, 'paper', key), error => {
    assert.ok(isAmbiguousOrderError(error))
    assert.equal(isDefiniteRejectionError(error), false)
    const receipt = spotReceipt(error.spotResult, ticket)
    assert.ok(receipt.unknown && receipt.detailed)
    assert.match(receipt.message, /已成交 3 股.*\$297\.00.*\$2\.00[\s\S]*剩餘委託 7 股.*\$700\.85/)
    assert.match(receipt.message, /5 股送出結果待確認[\s\S]*結果不明.*歷史委託.*切勿重複送單/)
    assert.doesNotMatch(receipt.message, /未送出|已拒單/)
    markPendingOrderUnknown('spot', 'paper', 'split-test', '買進 TEST', error.message, key, body.requested_quantity)
    return true
  })
  assert.equal(keyFor(), key)
  assert.equal(getUnresolvedUnknownOrders().length, 1)
  const now = Date.now()
  t.mock.method(Date, 'now', () => now + 16_000)
  const legs = [{ idempotency_key: key + '|twleg|0', status: 'partially_filled', quantity: 10 },
    { idempotency_key: key + '|twleg|1', status: 'unknown', quantity: 5 }]
  assert.equal(reconcileUnknownOrderAlertsWithOrders('paper', legs).length, 0)
  legs[1].status = 'cancelled'
  assert.equal(reconcileUnknownOrderAlertsWithOrders('paper', legs).length, 1)
  assert.equal(getUnresolvedUnknownOrders().length, 0)
})

test('R18 P2-10 queued, working and fully booked receipts keep their distinct outcomes', () => {
  const queued = spotReceipt({ queued: true, compensation: { resolution_note: '等待處置解除' } }, ticket)
  assert.match(queued.message, /已排入開盤補償佇列.*等待處置解除/)
  assert.match(spotReceipt({ submitted: true }, ticket).message, /待模擬撮合成交/)
  const full = spotReceipt({ filled: true, order: {
    ...partial, status: 'filled', filled_quantity: 10, notional_usd: 990,
  } }, ticket)
  assert.match(full.message, /已成交 10 股.*\$990\.00.*\$2\.00[\s\S]*實扣 \$992\.00/)
  assert.doesNotMatch(full.message, /等待|預估/)
})
