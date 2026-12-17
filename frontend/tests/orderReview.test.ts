import assert from 'node:assert/strict'
import { test } from 'node:test'
import { isDeepStrictEqual } from 'node:util'
import { mockStorage } from './mockStorage.ts'
import { cancelReplyNotice, orderRowState } from '../src/utils/orderDisplay.ts'
import { orderNotice, reviewErrorNotice } from '../src/utils/orderNotice.ts'
import { isAmbiguousOrderError, isDefiniteRejectionError, isProcessingConflict, isReviewConflict } from '../src/utils/requestErrors.ts'
import { applySyncReport, reconcileDashboard, reconcileStatus } from '../src/utils/reconcileStatus.ts'
import { resolveVerifiedBrokerNetCash } from '../src/utils/cashDisplay.ts'
import { emptyTradingFeeds, refreshTradingFeeds, updateTradingFeeds } from '../src/utils/tradingFeeds.ts'
import {
  blankReviewFeeText, clearReviewIdempotencyKey, confirmManualReversal, pendingFillReview, reportReviewError,
  resolveIdempotencyKey, withReviewIdempotency,
} from '../src/utils/orderReview.ts'

const order = { id: 'local-1', updated_at: 'revision-1', created_at: 'initial' }
const review = {
  ...order, status: 'needs_review', quantity: 200, filled_quantity: 50, broker_order_id: 'synthetic',
  note: '分批買進 | 券商尚未確認撤單，請按「重新查詢並撤單」。',
}

test('R20 P1-06 cancel replies and notes use the latest review kind and distinguish a scheduled retry', () => {
  const message = '撤單要求已送出。未確認自動重試排程，請至券商核對後按「重新查詢並撤單」。'
  for (const fields of [
    { status: 'filled' }, { status: 'submitted' }, { review_kind: 'price_conflict' },
    { review_kind: 'deal_anomaly' }, { review_kind: 'tentative_price' }, { note: '曾請求撤單' },
  ]) {
    const order = { ...review, ...fields, next_cancel_retry_at: 'later' }
    const row = orderRowState(order)
    const reply = cancelReplyNotice(message, order)
    assert.match(reply, /撤單要求已送出/)
    assert.doesNotMatch(row.note + reply, /重新查詢並撤單|重試撤單/)
    assert.equal(row.retryReview, false)
  }
  const cancel = { ...review, review_kind: 'cancel_unverified', next_cancel_retry_at: 'later' }
  assert.match(cancelReplyNotice(message, cancel), /確認仍有掛單後再重試撤單/)
  assert.doesNotMatch(cancelReplyNotice(message, cancel), /重新查詢並撤單/)
  for (const fields of [{ manual_fill_reversed: true }, { last_fractional_qty: 0.5 }, { next_cancel_retry_at: ' ' }]) {
    const row = orderRowState({ ...cancel, ...fields })
    assert.match(row.badge.note, /無法確認會自動重試.*重新查詢並撤單/)
  }
  assert.match(cancelReplyNotice(message, review), /未確認撤銷.*重新查詢並撤單/)
  const conflicting = cancelReplyNotice('系統會在確認仍有掛單後自動重試。', { ...review, review_kind: 'price_conflict' })
  assert.match(conflicting, /成交價不一致/)
  assert.doesNotMatch(conflicting, /重試|撤單/)
})

test('R20 P2-07 explicit pre-dispatch blocks override 503 and timeout wording, never unknown outcomes', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const submit = () => api.placeSpotOrder({ symbol: 'TEST', action: 'SELL', quantity: 10, order_type: 'MKT', tif: 'ROD' }, 'paper_tw')
  let response: Response
  t.mock.method(globalThis, 'fetch', async () => response)
  for (const status of [400, 503]) {
    response = Response.json({ definitely_unsent: true, detail: '券商連線逾時，未取得報價。' }, { status })
    await assert.rejects(submit(), error => {
      assert.equal(error.definitelyUnsent, true)
      assert.equal(error.spotResult.definitely_unsent, true)
      assert.equal(isDefiniteRejectionError(error), true)
      assert.equal(isAmbiguousOrderError(error), false)
      assert.equal(error.orderOutcome, undefined)
      assert.match(error.message, /確定未送至券商.*券商連線逾時/)
      assert.doesNotMatch(error.message, /結果不明|切勿重複送單/)
      return true
    })
  }
  for (const [status, fields, headers] of [
    [503, {}, {}],
    [400, { definitely_unsent: true, unknown: true }, {}],
    [400, { definitely_unsent: true, execution_summary: { unknown_shares: 10 } }, {}],
    [409, { definitely_unsent: true }, { 'X-Idempotency-State': 'processing' }],
    [503, { definitely_unsent: true }, { 'X-Order-Outcome': 'unknown' }],
    [504, { compensation: { quantity: 5 } }, { 'X-Order-Outcome': 'unknown' }],
  ] as const) {
    response = Response.json({ detail: '請核對委託。', ...fields }, { status, headers })
    await assert.rejects(submit(), error => {
      assert.equal(isAmbiguousOrderError(error), true)
      assert.equal(isDefiniteRejectionError(error), false)
      assert.equal(error.orderOutcome, 'unknown')
      assert.notEqual(error.definitelyUnsent, true)
      assert.match(error.message, /委託結果不明/)
      if (status === 504) assert.equal(error.spotResult.compensation.quantity, 5)
      return true
    })
  }
})

test('R19-10 only in-flight 409 messages match, including both styles of parentheses', () => {
  for (const message of ['相同請求（X-Idempotency-Key）仍在處理中，請稍候', '相同操作(test)仍在處理中',
    '相同請求仍在處理中', 'processing', 'IN_PROGRESS', 'in progress', 'in-progress']) {
    assert.ok(isProcessingConflict({ status: 409, message }))
    assert.equal(isProcessingConflict({ status: 503, message }), false)
  }
  for (const message of ['processing completed', '已完成 processing', '相同操作（核對）已完成', '拆單計畫已變更']) {
    assert.equal(isProcessingConflict({ status: 409, message }), false)
  }
})

test('R19-10 and R19-15 keep the code and classify pre-dispatch errors independently of a spot receipt', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const unsent = { detail: '寫入佇列已滿', definitely_unsent: true }
  const responses = [
    Response.json({ code: 'split_plan_changed' }, { status: 409 }),
    Response.json(unsent, { status: 503, headers: { 'Retry-After': '1' } }),
    Response.json({ ...unsent, idempotency_state: 'processing' }, { status: 409 }),
    Response.json(unsent, { status: 503, headers: { 'X-Order-Outcome': 'unknown' } }),
    Response.json({ definitely_unsent: 'true' }, { status: 503 }),
  ]
  t.mock.method(globalThis, 'fetch', async () => responses.shift())
  await assert.rejects(api.placeSpotOrder({
    symbol: 'TEST', action: 'SELL', quantity: 1, order_type: 'MKT', tif: 'ROD',
  }, 'paper_tw'), { status: 409, code: 'split_plan_changed' })
  const request = () => api.tradeCustomETF('test', { action: 'BUY', budget_usd: 500 }, 'paper')
  await assert.rejects(request(), error => {
    assert.equal(error.spotResult, undefined)
    assert.equal(error.definitelyUnsent, true)
    assert.ok(isDefiniteRejectionError(error))
    assert.match(error.message, /寫入佇列忙碌，此筆委託確定未送出，請稍後再試/)
    return true
  })
  while (responses.length) await assert.rejects(request(), error => {
    assert.ok(isAmbiguousOrderError(error))
    assert.equal(error.definitelyUnsent, undefined)
    return true
  })
})

test('R20-05 bot and grid retries keep the same key across a 503 until a confirmed refusal', async t => {
  mockStorage(t)
  const { api, getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const { beginOrderSubmission } = await import('../src/utils/orderSubmissionGuard.ts')
  const grid = {
    symbol: 'TEST', lower_price: 10, upper_price: 20, grid_count: 5, grid_mode: 'arithmetic', budget_usd: 500,
  } as const
  const sent: string[] = []
  let response: Response | undefined
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    sent.push(init.headers['X-Idempotency-Key'])
    if (!response) throw new TypeError('connection dropped')
    return response
  })
  for (const [kind, prefix, summary, send] of [
    ['bot', 'bot', '建立 TEST 機器人', key => api.createBot({ symbol: 'TEST' }, 'paper', key)],
    ['bot', 'bot', '建立 TEST 普通網格', key => api.createClassicGridBot(grid, key, 'paper')],
    ['bot', 'cge', '修改 TEST 普通網格參數', key => api.editClassicGrid('test', grid, key, 'paper')],
    ['manual_bot', 'man', 'TEST 手動加碼', key => api.manualOrder('test', 'BUY', 1, 'paper', key)],
    ['bot', 'cgext', '提取 TEST 網格套利', key => api.extractGridProfit('test', 20, key, 'paper')],
  ] as const) {
    sent.length = 0
    const begin = () => beginOrderSubmission(kind, 'paper', summary, prefix, summary)
    const submit = async () => {
      const attempt = begin()
      const error = await send(attempt.key).then(() => assert.fail('expected a rejected request'), e => e)
      return attempt.fail(error, error.message)
    }
    response = undefined
    assert.equal((await submit()).rejected, false)
    const before = getUnresolvedUnknownOrders()
    const key = sent[0]
    assert.ok(key && before.length === 1 && before[0].key === key)
    response = Response.json({ definitely_unsent: true }, { status: 503, headers: { 'Retry-After': '1' } })
    const retry = await submit()
    assert.equal(retry.rejected, false)
    assert.ok(retry.message.includes(`寫入佇列忙碌，本次重試確定未送出。前次${summary}結果仍不明`))
    assert.doesNotMatch(retry.message, /稍後再試/)
    assert.deepEqual(getUnresolvedUnknownOrders(), before)

    response = Response.json({ idempotent_replay: true, detail: '原委託已拒單' },
      { status: 400, headers: { 'X-Order-Outcome': 'rejected' } })
    assert.equal((await submit()).rejected, true)
    assert.deepEqual(sent, [key, key, key])
    assert.deepEqual(getUnresolvedUnknownOrders(), [])

    response = Response.json({ detail: '交易條件不符' }, { status: 422 })
    assert.equal((await submit()).rejected, true)
    assert.notEqual(sent[3], key)
    assert.deepEqual(getUnresolvedUnknownOrders(), [])
    assert.notEqual(begin().key, sent[3])
  }
})

test('R20-05 late results cannot change a newer unknown order with the same signature', async t => {
  mockStorage(t)
  const { getUnresolvedUnknownOrders } = await import('../src/api.ts')
  const { beginOrderSubmission } = await import('../src/utils/orderSubmissionGuard.ts')
  const begin = () => beginOrderSubmission('bot', 'paper', 'same', 'bot', '建立 TEST 機器人')
  const first = begin()
  first.clear()
  const next = begin()
  next.markUnknown('待核對')
  const before = getUnresolvedUnknownOrders()
  first.markUnknown('舊委託')
  first.fail({ status: 503, definitelyUnsent: true }, '佇列已滿')
  assert.notEqual(first.key, next.key)
  assert.deepEqual(getUnresolvedUnknownOrders(), before)
  assert.equal(begin().key, next.key)
})

test('R19 M10 only an unverified cancel permits retry, even with stale cancellation notes or timers', () => {
  for (const [fields, reason] of [
    [{ review_kind: 'price_conflict', tentative_fill_price: true }, /成交價不一致/],
    [{ review_kind: 'deal_anomaly' }, /成交明細不完整/],
    [{ review_kind: 'tentative_price' }, /估算值/],
    [{ pricing_requires_deals: true }, /逐筆成交/],
    [{ tentative_fill_price: true }, /估算值/],
    [{ review_kind: 'future_reason' }, /回報仍待確認/],
  ] as const) {
    const row = orderRowState({ ...review, next_cancel_retry_at: 'later', ...fields })
    assert.equal(row.canResolve, true)
    assert.equal(row.full, false)
    assert.equal(row.retryReview, false)
    assert.equal(row.canCancel, false)
    assert.match(row.badge.note, reason)
    assert.match(row.badge.note, /自動.*請.*核對|自動.*請.*查閱/)
    assert.match(row.note, /分批買進/)
    assert.doesNotMatch(row.badge.note + row.note, /撤單|撤銷|[a-z]+_[a-z]+|synthetic/)
  }
  const full = orderRowState({ ...review, review_kind: 'deal_anomaly', filled_quantity: 200 })
  assert.ok(full.full && full.canResolve && !full.canCancel)
  const active = orderRowState({ ...review, status: 'partially_filled', pricing_requires_deals: true, note: '' })
  assert.ok(active.canCancel && !active.retryReview && !active.canResolve)
  assert.match(active.badge.note, /自動核對逐筆成交/)
})

test('R19 M10 cancel retry requires positive evidence, remaining shares and a real broker reference', () => {
  for (const fields of [
    { review_kind: 'cancel_unverified', note: '' }, {}, { note: '券商撤單與成交數量待核對，仍保留剩餘圈存。' },
  ]) {
    const row = orderRowState({ ...review, ...fields })
    assert.ok(row.retryReview && row.canCancel && row.canResolve)
    assert.match(row.badge.note, /150 股未確認撤銷.*無法確認會自動重試.*請先核對.*重新查詢並撤單/)
  }
  const scheduled = orderRowState({ ...review, review_kind: 'cancel_unverified', next_cancel_retry_at: 'later' })
  assert.match(scheduled.badge.note, /自動查詢.*確認仍有掛單後再重試撤單/)
  for (const fields of [
    { note: '' }, { note: '請求撤單' }, { note: '成交價待確認' }, { note: '尚未確認撤單 | 價格有異' },
    { broker_order_id: '  ' }, { broker_order_id: 'REJ-test' }, { broker_order_id: 'MANUAL-test' },
    { review_kind: 'cancel_unverified', filled_quantity: 200 },
  ]) {
    const row = orderRowState({ ...review, ...fields })
    assert.ok(!row.canCancel && !row.retryReview && row.canResolve)
    assert.doesNotMatch(row.badge.note, /重新查詢並撤單/)
  }
  for (const status of ['submitted', 'partially_filled', 'cancel_pending']) {
    const row = orderRowState({ ...review, status })
    assert.ok(row.canCancel && !row.retryReview)
  }
})

const price = {
  action: 'mark_filled', fill_price: 99.1234, filled_quantity: 100, fee_usd: 0, broker_order_id: 'synthetic',
}
const feeOnly = { action: 'mark_filled', fee_only: true, filled_quantity: 100, fee_usd: 1.25 }

function fixture() {
  const keys = new Map<string, string>()
  let next = 0
  const makeKey = (prefix: string) => prefix + '-' + ++next
  const resolve = (input = price, row = order, account = 'paper') =>
    resolveIdempotencyKey(keys, account, row, input, makeKey)
  return { keys, makeKey, resolve }
}

test('F14 canonical order, revision and instruction isolate retries and preserve explicit zero', () => {
  const { keys, resolve } = fixture()
  const first = resolve()
  assert.equal(resolve({ ...price, fill_price: Number('099.12340'), broker_order_id: ' synthetic ', fee_only: false }), first)
  const otherAccount = resolve(price, order, 'paper_tw')
  const otherOrder = resolve(price, { ...order, id: 'local-2' })
  assert.notEqual(otherAccount, first)
  assert.notEqual(otherOrder, first)
  assert.equal(resolve(), first)
  for (const changed of [
    { fill_price: 99.1235 }, { filled_quantity: 99 }, { fee_usd: undefined }, { fee_usd: 1.25 },
    { broker_order_id: 'another' }, { fee_only: true }, { action: 'mark_cancelled' }, { note: '更正' },
  ]) {
    const key = resolve()
    assert.notEqual(resolve({ ...price, ...changed }), key)
    assert.notEqual(resolve(), key)
  }
  const original = resolve()
  const revised = resolve(price, { ...order, updated_at: 'revision-2' })
  assert.notEqual(revised, original)
  const initial = resolve(price, { ...order, updated_at: '' })
  assert.equal(resolve(price, { ...order, updated_at: null }), initial)
  assert.notEqual(resolve(price, { ...order, updated_at: '', created_at: 'other' }), initial)
  assert.equal(keys.size, 3)
  clearReviewIdempotencyKey(keys, 'paper', order)
  assert.equal(keys.size, 2)
  assert.equal(resolve(price, order, 'paper_tw'), otherAccount)
  assert.equal(resolve(price, { ...order, id: 'local-2' }), otherOrder)
})

test('F14 only definite rejection or confirmation retires an unresolved review key', async () => {
  for (const input of [price, feeOnly, { action: 'mark_cancelled' }]) {
    const { keys, makeKey } = fixture()
    const run = (fn: (key: string) => Promise<{ ok: boolean }>) =>
      withReviewIdempotency(keys, 'paper', order, input, makeKey, fn)
    const failures = [
      new Error('操作逾時'), new Error('NETWORK_UNREACHABLE'), { status: 500 }, { status: 504 },
      { status: 400, orderOutcome: 'unknown' }, { status: 422, isAmbiguousOrder: true },
      { status: 400, message: '等待對帳' }, { status: 422, message: '連線中斷' },
    ]
    for (const reason of failures) {
      await assert.rejects(run(async key => { assert.equal(key, 'res-1'); throw reason }), err => err === reason)
    }
    await run(async key => { assert.equal(key, 'res-1'); return { ok: false } })
    await run(async key => { assert.equal(key, 'res-1'); return { ok: true } })
    assert.equal(keys.size, 0)
    await assert.rejects(run(async key => {
      assert.equal(key, 'res-2')
      throw Object.assign(new Error('手續費格式錯誤'), { status: 422 })
    }), /手續費格式錯誤/)
    assert.equal(keys.size, 0)
    await run(async key => { assert.equal(key, 'res-3'); return { ok: true } })
  }
})

test('F14 a late confirmation cannot clear the key for a different revision', async () => {
  const { keys, makeKey, resolve } = fixture()
  const oldRequest = withReviewIdempotency(keys, 'paper', order, price, makeKey, async () => ({ ok: true }))
  const newer = { ...order, updated_at: 'revision-2' }
  const active = resolve(price, newer)
  await oldRequest
  assert.equal(resolve(price, newer), active)
})

test('F14 review HTTP retries send the same header and fee-only payload, and reversal starts a fresh attempt', async t => {
  mockStorage(t)
  const calls: Array<{ path: string, key?: string, body: unknown, timeout: number }> = []
  let timeout = 0
  const realTimer = globalThis.setTimeout
  t.mock.method(globalThis, 'setTimeout', (fn, ms) => {
    timeout = ms
    return realTimer(fn, ms)
  })
  t.mock.method(globalThis, 'fetch', async (path, init) => {
    calls.push({ path, key: init.headers['X-Idempotency-Key'], body: JSON.parse(init.body), timeout })
    if (calls.length === 1) throw new DOMException('Timed out', 'AbortError')
    if (calls.length === 2) throw new TypeError('connection interrupted')
    if (calls.length === 3) return Response.json({ detail: '尚未確認' }, { status: 503 })
    return Response.json({ ok: true, order })
  })
  const { api } = await import('../src/api.ts')
  const { keys, makeKey, resolve } = fixture()
  const submit = () => withReviewIdempotency(keys, 'paper', order, feeOnly, makeKey,
    key => api.resolveReviewOrder(order.id, feeOnly, 'paper', key))
  await assert.rejects(submit(), /逾時/)
  await assert.rejects(submit(), { message: /本機帳務核對連線中斷/, orderOutcome: 'unknown' })
  await assert.rejects(submit(), { status: 503 })
  assert.equal((await submit()).ok, true)
  assert.equal(keys.size, 0)
  for (const call of calls) {
    assert.equal(call.path, '/api/orders/local-1/resolve-review')
    assert.equal(call.key, 'res-1')
    assert.deepEqual(call.body, feeOnly)
    assert.ok(call.timeout >= 30000)
  }
  const pending = resolve()
  assert.notEqual(pending, 'res-1')
  const reversed = await confirmManualReversal(keys, 'paper', manualOrder, makeKey, async () => true,
    (key, request) => api.reverseManualFill(order.id, request, 'paper', key))
  assert.ok(reversed?.ok)
  assert.equal(keys.size, 0)
  assert.equal(calls.at(-1)?.path, '/api/orders/local-1/reverse-manual-fill')
  assert.equal(calls.at(-1)?.key, 'rev-3')
  assert.deepEqual(calls.at(-1)?.body, reversal)
  assert.ok(calls.at(-1)!.timeout >= 30000)
  assert.notEqual(resolve(), pending)
})

const revision = {
  order_id: order.id, updated_at: order.updated_at, status: 'filled', filled_qty: 100,
  gross: 99000000, fee: 12500, cumulative: 99000000, fee_verified: true, tentative: true, reversed: true,
}
const manualOrder = {
  ...order, symbol: 'TEST', manually_filled: true, booked_fee_usd: 1.25,
  review_revision: { ...revision, reversed: false, snapshot: 'first-snapshot' },
}
const reversal = { expected_revision: manualOrder.review_revision, note: '人工輸入更正沖銷' }

test('R18 P1-02 a delayed reversal uses the dialog revision, refreshes once and preserves the other client’s correction', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const { keys, makeKey, resolve } = fixture()
  const other = resolve(price, order, 'paper_tw')
  const confirmed = Promise.withResolvers<boolean>()
  // B's edit shares A's timestamp. Only the opaque server revision distinguishes the two.
  const corrected = { ...manualOrder, booked_fee_usd: 2,
    review_revision: { ...manualOrder.review_revision, snapshot: 'new-snapshot', fee: 20000 } }
  let current = manualOrder
  const calls: string[] = []
  const reversals: unknown[] = []
  t.mock.method(globalThis, 'fetch', async (path, init) => {
    calls.push(path)
    if (path === '/api/orders') return Response.json([current])
    if (path.endsWith('/resolve-review')) {
      current = corrected
      return Response.json({ ok: true, order: current })
    }
    const body = JSON.parse(init.body)
    reversals.push({ key: init.headers['X-Idempotency-Key'], body })
    if (!isDeepStrictEqual(body.expected_revision, current.review_revision)) {
      return Response.json({ detail: '委託核對版本已變更或缺失，未沖銷。' }, { status: 409 })
    }
    current = manualOrder
    return Response.json({ ok: true, order: current })
  })
  const [opened] = await api.getOrders('paper')
  let feeds = { ...emptyTradingFeeds, orders: [opened] }
  const notices: string[] = []
  const delayed = confirmManualReversal(keys, 'paper', opened, makeKey, () => confirmed.promise,
    (key, request) => api.reverseManualFill(opened.id, request, 'paper', key))
  assert.deepEqual([...keys.values()], [other])
  const edit = await api.resolveReviewOrder(opened.id,
    { ...feeOnly, fee_usd: 2, expected_revision: opened.review_revision }, 'paper', 'res-client-b')
  // Even an in-place update of the displayed row cannot change the open dialog's target.
  Object.assign(opened.review_revision!, edit.order.review_revision)
  confirmed.resolve(true)
  await delayed.then(() => assert.fail('stale reversal succeeded'), async error => {
    assert.ok(isReviewConflict(error))
    assert.equal(isProcessingConflict(error), false)
    assert.equal(error.idempotencyState, undefined)
    await reportReviewError('沖銷', error, opened, text => notices.push(text),
      () => refreshTradingFeeds(api, 'paper', update => { feeds = updateTradingFeeds(feeds, update) }, false))
  })
  assert.deepEqual(reversals, [{ key: 'rev-2', body: reversal }])
  assert.deepEqual(calls, ['/api/orders', '/api/orders/local-1/resolve-review',
    '/api/orders/local-1/reverse-manual-fill', '/api/orders'])
  assert.deepEqual([...keys.values()], [other])
  assert.deepEqual(current, corrected)
  assert.deepEqual(feeds.orders, [corrected])
  assert.match(notices[0], /更正.*未執行沖銷.*保留.*核對最新.*重新發起沖銷/)
  assert.doesNotMatch(notices[0], /送單|重複入帳|expected_revision|409/)
})

test('R18 P1-02 missing or unrelated revisions and cancelled dialogs never start a reversal', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const fetch = t.mock.method(globalThis, 'fetch', async () => assert.fail('unexpected write'))
  const { keys, makeKey, resolve } = fixture()
  const pending = resolve()
  const send = async () => assert.fail('unexpected write')
  for (const row of [order, { ...manualOrder, id: 'local-2' }]) {
    await assert.rejects(confirmManualReversal(keys, 'paper', row, makeKey, async () => true, send), /未執行沖銷.*重新整理/)
  }
  assert.equal(await confirmManualReversal(keys, 'paper', manualOrder, makeKey, async () => false, send), null)
  await assert.rejects(api.reverseManualFill('local-2', reversal, 'paper', 'rev-test'), /未執行沖銷/)
  assert.equal(fetch.mock.callCount(), 0)
  assert.deepEqual([...keys.values()], [pending])
})

test('R18 P2-13 processing preserves review and reversal requests across reads until an explicit retry', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  for (const reverse of [false, true]) {
    const { keys, makeKey } = fixture()
    const calls: unknown[] = []
    const fetch = t.mock.method(globalThis, 'fetch', async (path, init) => {
      if (path === '/api/orders') return Response.json([manualOrder])
      calls.push({ path, key: init.headers['X-Idempotency-Key'], body: JSON.parse(init.body) })
      if (calls.length === 1) return Response.json({ detail: '請勿重複操作' },
        { status: 409, headers: { 'X-Idempotency-State': 'processing' } })
      return Response.json({ ok: true, order: manualOrder })
    })
    const run = row => reverse
      ? confirmManualReversal(keys, 'paper', row, makeKey, async () => true,
        (key, request) => api.reverseManualFill(row.id, request, 'paper', key))
      : withReviewIdempotency(keys, 'paper', row, feeOnly, makeKey,
        (key, request) => api.resolveReviewOrder(row.id, request, 'paper', key))
    await assert.rejects(run(manualOrder), error => {
      assert.equal(error.status, 409)
      assert.equal(error.idempotencyState, 'processing')
      assert.ok(isProcessingConflict(error))
      assert.ok(isAmbiguousOrderError(error))
      assert.equal(isReviewConflict(error), false)
      assert.equal(isDefiniteRejectionError(error), false)
      const message = reviewErrorNotice(reverse ? '沖銷' : '補登手續費', error)
      assert.match(message, /本機.*仍在處理中.*保留原操作識別碼.*重新整理.*核對委託與帳款/)
      assert.doesNotMatch(message, /已沖銷|未執行|送單|409|processing/)
      return true
    })
    const [refreshed] = await api.getOrders('paper')
    assert.equal(calls.length, 1)
    assert.deepEqual([...keys.values()], [reverse ? 'rev-1' : 'res-1'])
    const draft = pendingFillReview(keys, 'paper', refreshed, true)
    assert.equal(draft?.fee_usd, reverse ? undefined : feeOnly.fee_usd)
    assert.equal(pendingFillReview(keys, 'paper', refreshed, false), undefined)
    assert.equal(pendingFillReview(keys, 'paper_tw', refreshed, true), undefined)
    assert.equal(pendingFillReview(keys, 'paper', { ...refreshed, review_revision: revision }, true), undefined)
    assert.ok((await run(refreshed))?.ok)
    assert.equal(calls.length, 2)
    assert.deepEqual(calls[1], calls[0])
    assert.equal(keys.size, 0)
    assert.equal(pendingFillReview(keys, 'paper', refreshed, true), undefined)
    fetch.mock.restore()
  }
})

test('R19-10 processing signals survive hidden headers, an unambiguous review conflict retires only its attempt', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const { keys, makeKey, resolve } = fixture()
  const other = resolve(price, { ...order, id: 'another' })
  const detail = '相同操作仍在處理中，請先重新整理並核對本機帳款與委託紀錄，切勿重複操作'
  const inFlight = [
    Response.json({ detail }, { status: 409 }),
    Response.json({ detail: '相同請求（X-Idempotency-Key）仍在處理中，請先檢查歷史委託紀錄，切勿重複送單' }, { status: 409 }),
    Response.json({ detail: '相同操作(X-Idempotency-Key)仍在處理中' }, { status: 409 }),
    Response.json({ idempotency_state: 'processing' }, { status: 409 }),
    Response.json({ detail: '請稍後核對', idempotency_state: 'in_progress' }, { status: 409 }),
    Response.json({ detail }, { status: 409, headers: { 'X-Idempotency-State': 'conflict' } }),
  ]
  const responses = [
    ...inFlight,
    Response.json({ detail: '核對版本已變更' }, { status: 409, headers: { 'X-Idempotency-State': 'conflict' } }),
    Response.json({ detail: '已沖銷。expected_revision processing' }, { status: 409 }),
  ]
  t.mock.method(globalThis, 'fetch', async () => responses.shift())
  const run = () => withReviewIdempotency(keys, 'paper', manualOrder, price, makeKey,
    (key, request) => api.resolveReviewOrder(order.id, request, 'paper', key))
  for (let i = 0; i < inFlight.length; i++) await assert.rejects(run(), isProcessingConflict)
  assert.deepEqual([...keys.values()], [other, 'res-2'])
  const draft = pendingFillReview(keys, 'paper', manualOrder, false)
  assert.equal(draft?.fee_usd, 0)
  assert.equal(draft?.fill_price, price.fill_price)
  assert.equal(draft?.filled_quantity, price.filled_quantity)
  assert.equal(draft?.broker_order_id, price.broker_order_id)
  await assert.rejects(run(), error => {
    assert.equal(error.idempotencyState, 'conflict')
    assert.match(error.message, /核對最新.*重新發起人工核對/)
    return isReviewConflict(error)
  })
  assert.deepEqual([...keys.values()], [other])
  assert.equal(pendingFillReview(keys, 'paper', manualOrder, false), undefined)
  await assert.rejects(run(), isReviewConflict)
  assert.deepEqual([...keys.values()], [other])
  assert.equal(responses.length, 0)
})

test('R18 P2-13 an interrupted 409 body retains the processing header and the blank fee on retry', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const { keys, makeKey } = fixture()
  const interrupted = new Response(null, { status: 409, headers: { 'X-Idempotency-State': 'processing' } })
  interrupted.text = async () => { throw new TypeError('stream interrupted') }
  const calls: unknown[] = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    calls.push({ key: init.headers['X-Idempotency-Key'], body: JSON.parse(init.body) })
    return calls.length === 1 ? interrupted : Response.json({ ok: true, order: manualOrder })
  })
  const submit = input => withReviewIdempotency(keys, 'paper', manualOrder, input, makeKey,
    (key, request) => api.resolveReviewOrder(order.id, request, 'paper', key))
  const input = { ...price, fee_usd: undefined }
  await assert.rejects(submit(input), { status: 409, idempotencyState: 'processing', message: /仍在處理中/ })
  const draft = pendingFillReview(keys, 'paper', manualOrder, false)
  assert.ok(draft && draft.fee_usd === undefined)
  assert.equal(calls.length, 1)
  await submit({ ...input, fill_price: draft.fill_price, fee_usd: draft.fee_usd })
  assert.deepEqual(calls[1], calls[0])
  assert.equal(keys.size, 0)
})

test('R18 P3-02 blank fee explains retention of the verified booking, including zero, or recalculation', () => {
  for (const booked_fee_usd of [1.25, 0]) {
    const retained = blankReviewFeeText({ booked_fee_usd, fee_manually_verified: true }, 'USD')
    assert.match(retained, /保留.*已核對.*入帳.*手續費/)
    assert.ok(retained.includes('USD ' + booked_fee_usd))
    assert.doesNotMatch(retained, /重算|重新計算|均價/)
  }
  for (const fee_manually_verified of [false, undefined]) {
    const recalculated = blankReviewFeeText({ booked_fee_usd: 17, fee_manually_verified }, 'TWD')
    assert.match(recalculated, /依新的成交均價重新計算手續費/)
    assert.doesNotMatch(recalculated, /保留|已核對/)
  }
})

test('H05 identical timestamps still separate revisions, independent of JSON member order', async () => {
  const { resolve, keys, makeKey } = fixture()
  const original = resolve()
  const reversed = { ...order, review_revision: revision }
  const key = resolve(price, reversed)
  assert.notEqual(key, original)
  assert.equal(resolve(price, { ...order, review_revision: Object.fromEntries(Object.entries(revision).reverse()) }), key)
  const late = withReviewIdempotency(keys, 'paper', reversed, price, makeKey, async () => {
    throw Object.assign(new Error('委託已變更'), { status: 409 })
  })
  const changed = { ...order, review_revision: { ...revision, fee: 0 } }
  const active = resolve(price, changed)
  assert.notEqual(active, key)
  await assert.rejects(late, isReviewConflict)
  assert.equal(resolve(price, changed), active)
  await assert.rejects(withReviewIdempotency(keys, 'paper', changed, price, makeKey, async () => {
    throw { status: 409, orderOutcome: 'unknown' }
  }), isAmbiguousOrderError)
  assert.equal(resolve(price, changed), active)
})

test('H05 a revision mismatch on manual closeout retires only the conflicting attempt', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const { keys, makeKey, resolve } = fixture()
  const other = resolve(price, order, 'paper_tw')
  const row = { ...order, review_revision: revision }
  const closeout = { action: 'mark_cancelled' }
  let writes = 0
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    writes++
    assert.deepEqual(JSON.parse(init.body), { ...closeout, expected_revision: revision })
    return Response.json({ detail: 'expected_revision mismatch' }, { status: 409 })
  })
  await assert.rejects(withReviewIdempotency(keys, 'paper', row, closeout, makeKey,
    (key, input) => api.resolveReviewOrder(row.id, input, 'paper', key)), isReviewConflict)
  assert.equal(writes, 1)
  assert.deepEqual([...keys.values()], [other])
})

// A stream can hang even when its transport ignores cancellation after delivering the headers.
function stalledBody(status = 200) {
  const started = Promise.withResolvers<void>()
  const res = new Response(null, { status })
  res.text = () => {
    started.resolve()
    return new Promise<string>(() => {})
  }
  return { res, started: started.promise }
}

test('L01 stalled fee edit → price confirmation → reversal → stale replay → explicit fresh review', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  t.mock.timers.enable({ apis: ['setTimeout'] })
  const { keys, makeKey } = fixture()
  const stalled = stalledBody()
  const ledger = Promise.withResolvers<Response>()
  const ordersReceived = Promise.withResolvers<void>()
  const calls: Array<{ key: string, body: unknown }> = []
  const tentative = { ...order, symbol: 'TEST', status: 'filled', tentative_fill_price: true, quantity: 100 }
  const adjusted = { ...tentative, booked_fee_usd: 1.25 }
  const confirmed = { ...adjusted, tentative_fill_price: false, manually_filled: true,
    review_revision: { ...manualOrder.review_revision, tentative: false } }
  const reversed = { ...adjusted, manual_fill_reversed: true, review_revision: revision }
  const green = {
    status: 'matched', positions_verified: true, message: '券商對帳一致。', last_sync_at: '2026-01-01T01:00:00Z',
    cash: { supported: true, status: 'matched', effective_broker_cash_usd: 500 },
  }
  let signal: AbortSignal
  let current = tentative
  t.mock.method(globalThis, 'fetch', async (path, init) => {
    if (path === '/api/orders') return Response.json([current])
    if (path === '/api/ledger') return ledger.promise
    if (path === '/api/broker/sync') return Response.json({ synced_events: [], reconciliation: {
      status: 'unavailable', positions_verified: false, last_sync_at: '2026-01-01T01:01:00Z',
      message: '委託同步尚未完成，請重新查詢並核對成交、庫存與帳款。',
    } })
    if (path.endsWith('/reverse-manual-fill')) {
      assert.deepEqual(current, confirmed)
      assert.deepEqual(JSON.parse(init.body).expected_revision, confirmed.review_revision)
      assert.equal(init.headers['X-Idempotency-Key'], 'rev-other-tab')
      current = reversed
      return Response.json({ ok: true, order: adjusted })
    }
    assert.equal(path, '/api/orders/local-1/resolve-review')
    calls.push({ key: init.headers['X-Idempotency-Key'], body: JSON.parse(init.body) })
    switch (calls.length) {
      case 1:
        signal = init.signal
        return stalled.res
      case 2:
        current = adjusted
        return Response.json({ ok: true, order: current })
      case 3:
        current = confirmed // The server committed but the client did not receive the result.
        return Response.json({ detail: '本機帳務核對逾時，入帳結果尚未確認。' }, { status: 504 })
      case 4:
        return Response.json({ detail: '已沖銷。expected_revision processing' }, { status: 409 })
      case 5:
        return Response.json({ ok: true, order: confirmed })
      default:
        throw new Error('Unexpected review')
    }
  })
  const submit = (row, input) => withReviewIdempotency(keys, 'paper', row, input, makeKey,
    (key, body) => api.resolveReviewOrder(row.id, body, 'paper', key))
  const first = submit(tentative, feeOnly)
  await stalled.started
  t.mock.timers.tick(29_999)
  assert.equal(signal.aborted, false)
  t.mock.timers.tick(1)
  assert.equal(signal.aborted, true)
  await assert.rejects(first, error => {
    assert.equal(error.orderOutcome, 'unknown')
    assert.equal(isAmbiguousOrderError(error), true)
    assert.equal(isDefiniteRejectionError(error), false)
    const notice = reviewErrorNotice('補登手續費', error)
    assert.match(notice, /本機帳務核對逾時.*重新整理.*帳款.*勿重複/)
    assert.doesNotMatch(notice, /送單|已送出|委託結果不明|AbortError/)
    return true
  })
  assert.deepEqual([...keys.values()], ['res-1'])
  assert.equal((await submit(tentative, feeOnly)).order.tentative_fill_price, true)
  assert.deepEqual(calls[0], { key: 'res-1', body: feeOnly })
  assert.deepEqual(calls[1], calls[0])
  await assert.rejects(submit(adjusted, price), { status: 504, orderOutcome: 'unknown', message: /本機帳務核對逾時/ })
  assert.deepEqual([...keys.values()], ['res-2'])
  // A different tab reverses the confirmed price while this tab still holds the unresolved key.
  assert.ok((await api.reverseManualFill(order.id,
    { note: '沖銷', expected_revision: confirmed.review_revision }, 'paper', 'rev-other-tab')).ok)
  await assert.rejects(submit(adjusted, price), error => {
    assert.ok(isReviewConflict(error))
    const notice = reviewErrorNotice('補登成交', error)
    assert.match(notice, /已沖銷.*核對最新委託狀態.*重新發起/)
    assert.doesNotMatch(notice, /processing|expected_revision|送單/)
    return true
  })
  assert.deepEqual(calls[3], calls[2])
  assert.equal(keys.size, 0)

  let feeds = { ...emptyTradingFeeds, orders: [tentative], ledger: [{ id: 'prior' }] }
  const refresh = refreshTradingFeeds(api, 'paper', update => {
    feeds = updateTradingFeeds(feeds, update)
    if (update.feed === 'orders') ordersReceived.resolve()
  })
  await ordersReceived.promise
  assert.deepEqual(feeds.orders, [reversed])
  const previous = { reconciliation: green }
  assert.equal(reconcileStatus(green, false).indicator, 'bg-[#00B578]')
  const result = await api.syncBroker('paper')
  const dashboard = applySyncReport(previous, result.reconciliation)
  ledger.reject(new Error('ledger offline'))
  await refresh
  assert.equal(feeds.ledgerFailed, true)
  assert.equal(feeds.ordersFailed, false)
  assert.deepEqual(feeds.ledger, [{ id: 'prior' }])
  assert.deepEqual(feeds.orders, [reversed])
  const cached = reconcileDashboard(dashboard, previous)
  assert.equal(cached.reconciliation.status, 'unavailable')
  assert.match(reconcileStatus(cached.reconciliation, false).indicator, /amber/)
  assert.equal(resolveVerifiedBrokerNetCash(green.cash, cached.reconciliation), null)
  assert.equal(calls.length, 4)
  assert.equal(keys.size, 0)
  assert.equal((await submit(feeds.orders[0], price)).ok, true)
  assert.deepEqual(calls[4], { key: 'res-3', body: { ...price, expected_revision: revision } })
  assert.equal(keys.size, 0)
})

test('M11 an interrupted response, including the body of a rejection, never retires pending context', async t => {
  mockStorage(t)
  const { api, getOrCreatePendingOrderKey, markPendingOrderUnknown, getUnresolvedUnknownOrders } = await import('../src/api.ts')
  t.mock.timers.enable({ apis: ['setTimeout'] })
  const { keys, makeKey, resolve } = fixture()
  const reviewKey = resolve()
  const submit = () => withReviewIdempotency(keys, 'paper', order, price, makeKey,
    (key, body) => api.resolveReviewOrder(order.id, body, 'paper', key))
  const spot = { symbol: 'TEST', action: 'BUY', quantity: 1, tif: 'DAY', order_type: 'LMT', limit_price: 15 }
  const basket = { action: 'BUY', budget_usd: 500 }
  const keyFor = kind => getOrCreatePendingOrderKey(kind, 'paper', kind, kind, '測試委託')
  let response: Response
  let signal: AbortSignal
  let sentKey: string
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    signal = init.signal
    sentKey = init.headers['X-Idempotency-Key']
    return response
  })
  for (const [kind, status, request] of [
    ['review', 409, submit],
    ['reverse', 200, () => api.reverseManualFill(order.id, reversal, 'paper', 'rev-test')],
    ['spot', 400, () => api.placeSpotOrder(spot, 'paper', keyFor('spot'))],
    ['etf', 200, () => api.tradeCustomETF('test', basket, 'paper', keyFor('etf'))],
  ]) {
    const stalled = stalledBody(status)
    response = stalled.res
    const result = request()
    await stalled.started
    t.mock.timers.tick(30_000)
    assert.equal(signal.aborted, true)
    await assert.rejects(result, error => {
      assert.ok(isAmbiguousOrderError(error))
      assert.equal(error.orderOutcome, 'unknown')
      assert.equal(isDefiniteRejectionError(error), false)
      assert.equal(isReviewConflict(error), false)
      if (kind === 'spot' || kind === 'etf') {
        assert.match(error.message, /委託結果不明.*切勿重複送單/)
        markPendingOrderUnknown(kind, 'paper', kind, '測試委託', error.message, sentKey)
        assert.equal(keyFor(kind), sentKey)
      } else {
        assert.match(error.message, /本機帳務核對逾時/)
        assert.doesNotMatch(error.message, /送單|可能已送出/)
      }
      return true
    })
    assert.equal(resolve(), reviewKey)
  }
  assert.deepEqual(getUnresolvedUnknownOrders().map(row => row.kind), ['spot', 'etf'])
  for (const failure of [new DOMException('cancelled', 'AbortError'), new TypeError('stream interrupted')]) {
    response = new Response(null, { status: 422 })
    response.text = async () => { throw failure }
    await assert.rejects(submit(), { orderOutcome: 'unknown', isAmbiguousOrder: true })
    assert.equal(resolve(), reviewKey)
  }
  response = new Response('{"ok":')
  await assert.rejects(submit(), { orderOutcome: 'unknown', message: /本機帳務核對回應不完整/ })
  assert.equal(resolve(), reviewKey)
  response = Response.json({ detail: 'NETWORK_UNREACHABLE' }, { status: 400 })
  await assert.rejects(submit(), { orderOutcome: 'unknown', message: /本機帳務核對/ })
  assert.equal(resolve(), reviewKey)
  response = Response.json({ detail: '委託可能已送出。processing' }, { status: 504 })
  await assert.rejects(api.reverseManualFill(order.id, reversal, 'paper', 'rev-test'), {
    status: 504, orderOutcome: 'unknown', message: /本機帳務核對逾時/,
  })
  response = Response.json({ ok: true, order })
  assert.equal((await submit()).ok, true)
  assert.equal(sentKey, reviewKey)
  t.mock.timers.tick(30_000)
  assert.equal(signal.aborted, false)
  assert.equal(keys.size, 0)
})

test('M07 a local correction never inherits market timeout wording or internal diagnostics', () => {
  const message = '機器人已進入下一輪（cycle_count < bot.cycle_count）。post_snap processing，請核對帳款。'
  for (const notice of [orderNotice(message), reviewErrorNotice('沖銷', new Error(message))]) {
    assert.doesNotMatch(notice, /cycle_count|bot\.|post_snap|processing|</)
    assert.match(notice, /機器人已進入下一輪.*請核對帳款/)
  }
  for (const action of ['沖銷', '補登成交', '結案']) {
    const notice = reviewErrorNotice(action, new Error('委託結果不明，可能已送出，切勿重複送單！'))
    assert.doesNotMatch(notice, /送單|已送出|委託結果不明/)
    assert.match(notice, /本機帳務.*核對委託與帳款/)
  }
  assert.equal(orderNotice('請核對 BRK.B 的成交價 123.45。'), '請核對 BRK.B 的成交價 123.45。')
})

test('M12 a failed order read preserves rows and a retry can authoritatively clear either history', async () => {
  let state = { ...emptyTradingFeeds, orders: [order] }
  const publish = update => { state = updateTradingFeeds(state, update) }
  await refreshTradingFeeds({
    getOrders: async () => { throw new Error('offline') },
    getLedger: async () => [{ id: 'new' }],
  }, 'paper', publish)
  assert.deepEqual(state.orders, [order])
  assert.ok(state.ordersFailed)
  assert.deepEqual(state.ledger, [{ id: 'new' }])
  assert.equal(state.ledgerFailed, false)
  await refreshTradingFeeds({
    getOrders: async () => [],
    getLedger: async () => [],
  }, 'paper', publish)
  assert.deepEqual(state, emptyTradingFeeds)
})
