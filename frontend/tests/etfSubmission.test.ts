import assert from 'node:assert/strict'
import { etfQuoteBlock } from '../src/utils/etfTradeControls.ts'
import { test } from 'node:test'
import { mockStorage } from './mockStorage.ts'

const etf = { id: 'basket-1', ticker: 'TEST' }
const buy = { action: 'BUY', budget_usd: 500, tif: 'DAY', slippage_limit_pct: 0.5, queue_for_open: true } as const
const busy = () => Response.json({ definitely_unsent: true, detail: '寫入佇列已滿' }, { status: 503 })
const basket = { ...etf, constituents: [{ symbol: 'AAA' }, { symbol: 'BBB' }] }
const clearBasket = { id: basket.id, has_pending_resume: false, has_unclear_orders: false, queued_comps_count: 0 }

test('R21 ETF timeout survives failed writes and a fresh panel, until every constituent is confirmed', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const writes = t.mock.method(sessionStorage, 'setItem', () => { throw new Error('quota exceeded') })
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    throw new DOMException('timeout', 'AbortError')
  })
  const firstPanel = { current: null }
  await submitEtfOrder(basket, buy, 'paper', firstPanel)
  const [original] = getUnresolvedUnknownOrders()
  assert.ok(original.key && original.key === keys[0])
  assert.equal(firstPanel.current?.key, original.key)
  assert.equal(original.etf?.expectedMinChildren, 2)
  const reads = t.mock.method(sessionStorage, 'getItem', () => { throw new Error('access denied') })
  const remounted = { current: null }
  await submitEtfOrder({ ...basket }, { ...buy }, 'paper', remounted)
  assert.deepEqual(keys, [original.key, original.key])
  assert.equal(remounted.current?.key, original.key)
  const [pending] = getUnresolvedUnknownOrders()
  assert.deepEqual(pending.etf, original.etf)
  const first = { idempotency_key: pending.key + '|0', symbol: 'AAA', status: 'submitted' }
  const second = { idempotency_key: pending.key + '|1', symbol: 'BBB', status: 'filled' }
  assert.deepEqual(reconcile('paper', [first, second]), [])
  t.mock.method(Date, 'now', () => pending.createdAt + 16_000)
  for (const rows of [[first], [first, first], [first, { ...second, symbol: 'AAA' }],
    [first, { ...second, status: 'needs_review' }], [first, { ...second, status: 'unexpected' }]]) {
    assert.deepEqual(reconcile('paper', rows, [clearBasket]), [])
    assert.deepEqual(getUnresolvedUnknownOrders(), [pending])
  }
  assert.deepEqual(reconcile('paper_tw', [first, second]), [])
  reads.mock.restore()
  assert.equal(getUnresolvedUnknownOrders()[0].key, original.key)
  assert.deepEqual(reconcile('paper', [first, second]), [])
  assert.deepEqual(reconcile('paper', [first, second], [clearBasket]), [{ record: pending, confirmedStatuses: ['submitted', 'filled'] }])
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  writes.mock.restore()
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R21 an incomplete ETF receipt preserves missing symbols and exact child keys through a timeout', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    const key = init.headers['X-Idempotency-Key']
    keys.push(key)
    if (keys.length > 2) throw new TypeError('connection dropped')
    return Response.json({
      planned_count: keys.length === 1 ? 4 : undefined, idempotent_replay: keys.length === 2,
      unknown: true, unknown_count: 1, queued_count: 1, skipped_count: 1,
      legs: [
        { symbol: 'AAA', status: 'filled', quantity: 10, order: { idempotency_key: key + '|leg|0' } },
        { symbol: 'CCC', status: 'queued', quantity: 5 },
        { symbol: 'DDD', status: 'skipped_limit', quantity: 3 },
      ],
    })
  })
  const full = { ...etf, constituents: [...basket.constituents, { symbol: 'CCC' }, { symbol: 'DDD' }] }
  const { receipt } = await submitEtfOrder(full, buy, 'paper', { current: null })
  assert.ok(receipt?.unknown)
  const [original] = getUnresolvedUnknownOrders()
  assert.equal(original.etf?.expectedMinChildren, 2)
  const replay = await submitEtfOrder(etf, buy, 'paper', { current: null })
  assert.ok(replay.receipt?.replay)
  assert.deepEqual(getUnresolvedUnknownOrders()[0].etf, original.etf)
  await submitEtfOrder(etf, buy, 'paper', { current: null })
  const [pending] = getUnresolvedUnknownOrders()
  assert.deepEqual(keys, Array(3).fill(original.key))
  assert.deepEqual(pending.etf, original.etf)
  t.mock.method(Date, 'now', () => pending.createdAt + 60_000)
  const first = { symbol: 'AAA', idempotency_key: pending.key + '|leg|0', status: 'filled' }
  const last = { symbol: 'BBB', idempotency_key: pending.key + '|leg|1', status: 'submitted' }
  assert.deepEqual(reconcile('paper', [first]), [])
  assert.deepEqual(reconcile('paper', [{ ...first, idempotency_key: pending.key + '|other' }, last]), [])
  assert.deepEqual(reconcile('paper', [first, { ...last, symbol: 'CCC' }]), [])
  assert.equal(reconcile('paper', [last, first]).length, 1)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R21 server-confirmed split lots require distinct child orders, even with only one known key', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const preview = {
    executable_legs_count: 1,
    legs: [{ symbol: 'AAA', action: 'BUY', current_price: 40, planned_shares: 1200, tw_legs: [{ quantity: 1000 }, { quantity: 200 }] }],
  }
  t.mock.method(globalThis, 'fetch', async (_, init) => Response.json({
    unknown: true, unknown_count: 1, planned_count: 2,
    legs: [{ symbol: 'AAA', quantity: 1000, status: 'submitted',
      order: { idempotency_key: init.headers['X-Idempotency-Key'] + '|0' } }],
  }))
  await submitEtfOrder(etf, buy, 'paper_tw', { current: null }, undefined, preview)
  const [pending] = getUnresolvedUnknownOrders()
  t.mock.method(Date, 'now', () => pending.createdAt + 16_000)
  const lot = { symbol: 'AAA', idempotency_key: pending.key + '|0', status: 'submitted' }
  const odd = { symbol: 'AAA', idempotency_key: pending.key + '|1', status: 'filled' }
  assert.deepEqual(reconcile('paper_tw', [lot, lot]), [])
  assert.deepEqual(reconcile('paper_tw', [lot, { ...odd, symbol: 'BBB' }]), [])
  assert.equal(reconcile('paper_tw', [lot, odd]).length, 1)
})

test('R21 exact ETF identities and the planned count both matter when the receipt lacks symbols', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const legs = ['child-a', 'child-b'].map(idempotency_key => ({
    status: 'unknown', quantity: 1, order: { idempotency_key },
  }))
  t.mock.method(globalThis, 'fetch', async () => Response.json({ planned_count: 3, unknown: true, legs }))
  await submitEtfOrder(etf, buy, 'paper', { current: null })
  const [pending] = getUnresolvedUnknownOrders()
  t.mock.method(Date, 'now', () => pending.createdAt + 20_000)
  const [a, b] = legs.map(leg => ({ ...leg.order, status: 'submitted' }))
  const c = { idempotency_key: pending.key + '|2', status: 'filled' }
  assert.deepEqual(reconcile('paper', [a, b]), [])
  assert.deepEqual(reconcile('paper', [a, b, b]), [])
  assert.deepEqual(reconcile('paper', [a, c, { ...c, idempotency_key: pending.key + '|other' }]), [])
  assert.equal(reconcile('paper', [a, b, c]).length, 1)
})

test('R21/R24-P1-16 unknown size needs a replay, a HOLD only needs confirmation of executable orders and live state', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders, reconcileUnknownOrderAlertsWithOrders: reconcile } = await import('../src/api.ts')
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    if (keys.length !== 2) throw new Error('no response')
    return Response.json({
      idempotent_replay: true, planned_count: 1, unknown: false, unknown_count: 0,
      legs: [{ symbol: 'AAA', status: 'filled', quantity: 5 }],
    })
  })
  await submitEtfOrder(etf, buy, 'paper', { current: null })
  const [pending] = getUnresolvedUnknownOrders()
  let now = pending.createdAt + 16_000
  t.mock.method(Date, 'now', () => now)
  const child = { idempotency_key: pending.key + '|0', status: 'filled', symbol: 'AAA' }
  assert.deepEqual(reconcile('paper', [child]), [])
  const replay = await submitEtfOrder(etf, buy, 'paper', { current: null })
  assert.ok(replay.receipt?.replay)
  assert.deepEqual(keys, [pending.key, pending.key])
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  const preview = {
    executable_legs_count: 1,
    legs: [{ symbol: 'AAA', action: 'BUY', current_price: 40, planned_shares: 5 },
      { symbol: 'BBB', action: 'HOLD', current_price: 60, planned_shares: 0 }],
  }
  await submitEtfOrder(basket, buy, 'paper', { current: null }, undefined, preview)
  assert.notEqual(keys[2], pending.key)
  now += 16_000
  const live = { ...child, idempotency_key: keys[2] + '|0' }
  assert.deepEqual(reconcile('paper', [live]), [])
  assert.deepEqual(reconcile('paper', [live], [{ ...clearBasket, has_unclear_orders: true }]), [])
  assert.equal(reconcile('paper', [live], [clearBasket]).length, 1)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
})

test('R20-05 unresolved ETF legs override a conflicting unsent marker and a replay refusal', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const ref = { current: null }
  const keys: string[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return Response.json({
      detail: '先前同識別碼委託已遭券商拒單', unknown_count: 1, definitely_unsent: keys.length === 1,
    }, { status: keys.length === 1 ? 503 : 400 })
  })
  for (let i = 0; i < 2; i++) {
    const { message } = await submitEtfOrder(etf, buy, 'paper', ref)
    assert.match(message, /結果不明.*切勿重複送單/)
    assert.doesNotMatch(message, /確定未送出|已遭券商拒單/)
    assert.deepEqual(getUnresolvedUnknownOrders().map(order => order.key), [keys[0]])
    assert.equal(ref.current?.key, keys[0])
  }
  assert.equal(keys[1], keys[0])
})

test('R20-05 after-hours ETF BUY keeps the original key and alert through a blocked retry and an unknown replay', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const ref = { current: null }
  const submit = () => submitEtfOrder(etf, buy, 'paper', ref)
  const calls = []
  const replay = {
    etf_id: etf.id, idempotent_replay: true, planned_count: 1, unknown: false,
    legs: [{ status: 'queued', quantity: 10 }], queued: true, queued_count: 1, unknown_count: 0,
  }
  t.mock.method(globalThis, 'fetch', async (url, init) => {
    calls.push({ url, key: init.headers['X-Idempotency-Key'], body: JSON.parse(init.body) })
    if (calls.length === 1) throw new TypeError('connection dropped')
    if (calls.length === 2) return busy()
    if (calls.length === 3) return Response.json({
      ...replay, queued_count: 0, unknown_count: 1, legs: [{ status: 'needs_review', quantity: 10 }],
    })
    return Response.json(replay)
  })

  assert.match((await submit()).message, /自組 ETF TEST 買進結果不明.*切勿重複送單/)
  const before = getUnresolvedUnknownOrders()
  const { key } = calls[0]
  assert.ok(key && before.length === 1 && before[0].unknownAlert)
  assert.equal(before[0].key, key)
  assert.deepEqual(ref.current, { sig: 'paper|basket-1|BUY|500.00||DAY|0.50', key })

  const writes = t.mock.method(sessionStorage, 'setItem')
  const blocked = await submit()
  assert.equal(blocked.message, '寫入佇列忙碌，本次重試確定未送出。前次自組 ETF TEST 買進結果仍不明，系統會自動核對，切勿重複送單。')
  assert.equal(writes.mock.callCount(), 0) // No clear, even transiently, and no alert timestamp reset.
  assert.deepEqual(getUnresolvedUnknownOrders(), before)
  assert.equal(ref.current?.key, key)

  const pending = await submit()
  assert.ok(pending.receipt?.unknown)
  assert.equal(getUnresolvedUnknownOrders()[0].key, key)
  assert.equal(ref.current?.key, key)
  const confirmed = await submit()
  assert.equal(confirmed.receipt?.unknown, false)
  assert.match(confirmed.message, /原委託最新狀態.*已預約 1 筆/)
  assert.equal(ref.current, null)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  assert.equal(calls.length, 4)
  for (const call of calls) {
    assert.match(call.url, /\/api\/custom-etfs\/basket-1\/trade$/)
    assert.equal(call.key, key)
    assert.deepEqual(call.body, buy)
  }
})

test('R20-05 ETF pre-dispatch and validation failures cannot settle a previous attempt, but a replay refusal can', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const ref = { current: null }
  const submit = () => submitEtfOrder(etf, buy, 'paper', ref)
  const keys: string[] = []
  let response = busy()
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return response
  })
  await submit()
  assert.equal(ref.current, null)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  response = Response.json({}, { status: 503 })
  assert.match((await submit()).message, /結果不明/)
  const [pending] = getUnresolvedUnknownOrders()
  assert.notEqual(keys[0], pending.key)
  const refusal = { detail: '先前同識別碼委託已遭券商拒單，請檢查原因。' }
  for (response of [
    Response.json({ definitely_unsent: true, detail: '券商連線逾時' }, { status: 400 }),
    Response.json({ definitely_unsent: true, ...refusal }, { status: 503 }),
    Response.json({ definitely_unsent: true, legs: [], unknown: false }),
    Response.json({ detail: '交易條件不符' }, { status: 422 }),
  ]) {
    const { message } = await submit()
    assert.match(message, /本次重試.*前次自組 ETF TEST 買進結果仍不明.*切勿重複送單/)
    assert.doesNotMatch(message, /稍後再試|未完成|已遭券商拒單/)
    assert.deepEqual(getUnresolvedUnknownOrders(), [pending])
    assert.equal(ref.current?.key, pending.key)
  }
  response = Response.json(refusal, { status: 400 })
  assert.match((await submit()).message, /先前同識別碼委託已遭券商拒單/)
  assert.equal(ref.current, null)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  assert.deepEqual(new Set(keys.slice(1)), new Set([pending.key]))
})
test('R29 missing or untradable quotes block paper and live ETF orders until a valid preview returns', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const fetch = t.mock.method(globalThis, 'fetch', async () => Response.json({
    planned_count: 1, legs: [{ symbol: 'AAA', action: 'BUY', quantity: 5, status: 'filled' }],
  }))
  const leg = { symbol: 'AAA', action: 'BUY', planned_shares: 5, current_price: 10 }
  const second = { symbol: 'BBB', action: 'HOLD', planned_shares: 0, current_price: 30 }
  const preview = { executable_legs_count: 1, sufficient_funds: true, legs: [leg, second] }
  const ref = { current: null }
  for (const patch of [{ has_untradable: true }, { has_untradable_quotes: true },
    ...[undefined, null, 0, -1, NaN, Infinity].map(current_price =>
      ({ has_untradable_quotes: false, legs: [leg, { ...second, current_price }] })),
    { legs: [{ ...leg, current_price: 0 }, second] }]) {
    for (const account of ['paper', 'paper_tw', 'live']) {
      const bad = { ...preview, ...patch }
      assert.match(etfQuoteBlock(bad), /報價.*無法送單.*自動重新試算/)
      const { receipt, message } = await submitEtfOrder(basket, buy, account, ref, undefined, bad)
      assert.equal(receipt, null)
      assert.equal(message, etfQuoteBlock(bad))
      assert.equal(ref.current, null)
    }
  }
  assert.equal(fetch.mock.callCount(), 0)
  assert.equal(sessionStorage.getItem('gridtrader_pending_orders_v1'), null)
  assert.equal(etfQuoteBlock(preview), '')
  assert.ok((await submitEtfOrder(basket, buy, 'paper', ref, undefined, preview)).receipt)
  assert.equal(fetch.mock.callCount(), 1)
})

test('R31 pure SELL needs quotes only for executable shares, including when another holding is locked', async t => {
  mockStorage(t)
  const { submitEtfOrder } = await import('../src/utils/etfSubmission.ts')
  const fetch = t.mock.method(globalThis, 'fetch', async () => Response.json({
    planned_count: 1, legs: [{ symbol: 'AAA', action: 'SELL', quantity: 100, status: 'filled' }],
  }))
  const held = { symbol: 'AAA', action: 'SELL', planned_shares: 100, held_shares: 100, current_price: 50 }
  const empty = { symbol: 'BBB', action: 'HOLD', planned_shares: 0, current_shares: 0, current_price: 0 }
  const locked = { ...empty, current_shares: 100, sellable_shares: 0 }
  const preview = { executable_legs_count: 1, legs: [held, empty] }
  const submit = (action, plan) => submitEtfOrder(basket, { action }, 'paper_tw', { current: null }, undefined, plan)
  assert.equal(etfQuoteBlock({ ...preview, action: 'SELL' }), '')
  assert.ok((await submit('SELL', preview)).receipt)
  for (const other of [locked, { ...locked, current_shares: undefined, held_shares: 100 }]) {
    assert.ok((await submit('SELL', { ...preview, legs: [held, other] })).receipt)
  }
  for (const action of ['BUY', 'REBALANCE']) {
    for (const other of [empty, locked]) {
      assert.match((await submit(action, { ...preview, legs: [{ ...held, action: 'BUY' }, other] })).message, /報價/)
    }
  }
  const unquoted = { ...locked, action: 'SELL', planned_shares: 1, sellable_shares: 1 }
  assert.match((await submit('SELL', { ...preview, legs: [held, unquoted] })).message, /報價/)
  assert.match((await submit('SELL', { ...preview, has_untradable: true })).message, /報價/)
  assert.match((await submit('SELL', { ...preview, legs: [locked], executable_legs_count: 0 })).message, /沒有可執行/)
  assert.equal(fetch.mock.callCount(), 3)
})

