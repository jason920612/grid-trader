import assert from 'node:assert/strict'
import { test } from 'node:test'
import { getUnresolvedUnknownOrders } from '../src/api.ts'
import { etfBotBuyQueue, hasActiveEtfQueue, isBatchQueued, manualOrderNotice, manualReceiptExpectation, manualReceiptUnknown, submitManualBotOrder } from '../src/utils/manualBotOrder.ts'
import { mockStorage } from './mockStorage.ts'

const bot = { id: 'bot', symbol: '2330', strategy_type: 'wide_grid', total_shares: 2000, tranches: [] }
const basket = { ...bot, custom_etf_id: 'fund', symbol: 'TEST' }
const lot = { symbol: '2330', status: 'submitted', quantity: 1000 }
const odd = { symbol: '2330', status: 'rejected', quantity: 100, message: '可用餘額不足' }
const queued = {
  etf_basket: true, queued: true, queued_comp_ids: ['a', 'b'], queued_shares: 1100,
  legs: [{ ...lot, status: 'rejected' }, odd], sent_quantity: 0,
  message: '券商暫時拒單，已自動排入 2 筆補償續買，共 1,100 股。可至預約／補償清單取消。',
}
const sellNotice = result => manualOrderNotice(result, bot, 'SELL', 'paper_tw')
const basketNotice = result => manualOrderNotice(result, basket, 'BUY', 'paper_tw')

test('R30 live today and next-day sale statuses include the odd lot once on replay', () => {
  const plan = { manualSharesToVerify: 2100, manualSplitCount: 2 }
  for (const [status, label] of [['queued', '已排隊'], ['executed', '已執行'], ['cancelled_user', '已手動取消'],
    ['expired_unfilled', '已逾期'], ['failed', '失敗']]) {
    const result = { idempotent_replay: true, order: lot, sent_quantity: 1000, failed_quantity: 100, partial_failure: true,
      today_compensation: { id: 'odd', quantity: 100, status }, t1_compensation: { id: 'next', quantity: 1000, status: 'executed' } }
    const notice = sellNotice(result)
    assert.match(notice, /今日已送出 1,000 股.*今日續送.*100 股.*隔日預約已執行 1,000 股/)
    assert.ok(notice.includes(label))
    assert.doesNotMatch(notice, /未送出|today_|queued|failed|expired_|cancelled_/)
    assert.equal(manualReceiptUnknown(result, plan), false)
    assert.equal(manualReceiptUnknown({ ...result, today_compensation: undefined }, plan), true)
    const split = { ...result, split_orders: [lot, { ...lot, quantity: 100, idempotency_key: 'comp:odd' }] }
    assert.equal(manualReceiptUnknown(split, plan), false)
    assert.equal(manualReceiptExpectation(plan, split).manualSharesToVerify, 2100)
  }
})

test('R30 full T+1 and ETF replays retire cached queue promises for every terminal status', () => {
  for (const [status, label] of [['cancelled_user', /取消/], ['executed', /已執行/], ['expired_unfilled', /逾期/], ['failed', /失敗/]]) {
    const comp = { id: 'a', quantity: 1100, status }
    for (const flag of [true, false]) {
      const sale = { idempotent_replay: true, queued: flag, status: 'queued', message: '已排隊，將於 09:00 送出',
        compensation: { ...comp, wait_code: 't1_locked' } }
      const replay = { ...queued, idempotent_replay: true, queued: flag, queued_compensations: [comp] }
      for (const text of [sellNotice(sale), sellNotice({ ...sale, compensation: comp }),
        sellNotice({ ...sale, compensation: comp, t1_queued_quantity: 1100 }), basketNotice(replay)]) {
        assert.match(text, label)
        assert.doesNotMatch(text, /已排隊|已排入|自動排入|可至.*取消|每日續掛|09:00|cancelled_|executed|expired_|failed/)
      }
      assert.equal(hasActiveEtfQueue(replay), false)
      assert.equal(manualReceiptUnknown(sale, { manualSharesToVerify: 1100 }), false)
      assert.equal(manualReceiptUnknown({ ...sale, compensation: comp }, { manualSharesToVerify: 1100 }), false)
      const mixed = basketNotice({ ...replay, sent_quantity: 1000, legs: [lot,
        { ...odd, message: '已排隊補買', retry_queued: true }] })
      assert.match(mixed, label)
      assert.doesNotMatch(mixed, /已排隊|已排入|自動排入/)
    }
  }
  for (const fields of [{ queued_shares: 0 }, { queued_comp_ids: [] }, { queued_compensations: [] }]) {
    const result = { ...queued, idempotent_replay: true, ...fields }
    assert.equal(hasActiveEtfQueue(result), false)
    assert.match(basketNotice(result), /沒有待送出.*核對/)
    assert.doesNotMatch(basketNotice(result), /已排隊|排入|1,100 股|可至.*取消/)
  }
  const mixed = { ...queued, queued_compensations: [
    { symbol: 'AAA', status: 'cancelled_user', quantity: 1000 }, { symbol: 'BBB', status: 'queued', quantity: 100 },
  ] }
  assert.ok(hasActiveEtfQueue(mixed))
  assert.match(basketNotice(mixed), /AAA 1,000 股已手動取消.*BBB 100 股已排隊/)
})

test('R31 refreshed mixed baskets suppress stale retry promises and preserve the rejection reason', () => {
  const rejected = { ...odd, message: '可用餘額不足，已排隊補買', retry_queued: true }
  for (const fields of [
    { legs: [lot, { ...rejected, retry_queued: false }] },
    { legs: [lot, rejected], queued: false, queued_shares: 0, has_pending_gap_intent: false },
  ]) {
    const result = { etf_basket: true, idempotent_replay: true, ...fields }
    const text = basketNotice(result)
    assert.match(text, /已送出 1,000 股.*遭拒單 100 股.*可用餘額不足/)
    assert.doesNotMatch(text, /已排隊補買|已排入|自動補買/)
    assert.equal(manualReceiptUnknown(result), false)
  }
})

test('R31 a full ETF bot sell shows sent orders and all skipped holdings with follow-up instructions', () => {
  const sold = { symbol: 'AAA', status: 'submitted', quantity: 100 }
  for (const fields of [
    { skipped_halted_symbols: ['BBB', 'CCC'], skipped_symbols: ['CCC'] },
    { skipped_symbols: ['BBB', 'CCC'], partial_failure: true, sent_quantity: 100 },
    { message: '手動全部賣出（略過停牌／不可出場：BBB、CCC）' },
    { message: '手動全部賣出。BBB、CCC 報價無法確認，未送出賣單，請核對持股並於行情恢復後另行處理' },
  ]) {
    const text = manualOrderNotice({ etf_basket: true, legs: [sold], ...fields }, basket, 'SELL', 'paper_tw')
    assert.match(text, /AAA 已送出 100 股/)
    assert.match(text, /BBB、CCC/)
    assert.equal(text.match(/CCC/g)?.length, 1)
    assert.match(text, /停牌|報價/)
    assert.match(text, /未送出|略過/)
    assert.match(text, /不會自動重送.*恢復.*出場/)
  }
})

test('R28 S3-R27-P1-03 a queued ETF buy is valid on the initial request and same-key recovery, unless an order remains unclear', async t => {
  mockStorage(t)
  let response = queued
  const keys = []
  t.mock.method(globalThis, 'fetch', async (_, init) => {
    keys.push(init.headers['X-Idempotency-Key'])
    return Response.json(response)
  })
  const submit = () => submitManualBotOrder(basket, 'BUY', 'paper_tw')
  const first = await submit()
  assert.equal(basketNotice(first.result), queued.message)
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  response = { ...queued, unknown_count: 1, legs: [{ ...odd, status: 'needs_review' }] }
  assert.match((await submit()).message, /待核對.*自動核對/)
  assert.equal(getUnresolvedUnknownOrders().length, 1)
  response = { ...queued, idempotent_replay: true }
  assert.ok((await submit()).result.queued)
  assert.equal(keys.at(-1), keys.at(-2))
  assert.deepEqual(getUnresolvedUnknownOrders(), [])
  assert.ok(manualReceiptUnknown({ ...queued, orders: [{ ...lot, status: 'unknown' }] }))
})

test('R28 S3-R27-P1-03 ETF notices prefer the queue receipt and provide a safe actionable fallback', () => {
  for (const message of [undefined, '', 'INTERNAL_QUEUE_ID', '暫時拒單']) {
    const notice = basketNotice({ ...queued, message })
    assert.match(notice, /補償續買.*2 筆.*1,100 股.*取消/)
    assert.doesNotMatch(notice, /30 個交易日|每日續掛|INTERNAL|下單失敗/)
  }
  assert.match(sellNotice({ queued: true, compensation: { wait_code: 'market_closed' } }), /每日續掛.*30 個交易日/)
  const classic = manualOrderNotice({ event: 'classic_grid_exit_armed', queued: true, message: '已啟動清倉。' },
    { ...bot, strategy_type: 'classic_grid' }, 'SELL', 'paper_tw')
  assert.equal(classic, '已啟動清倉。')
})

test('R28 S3-R27-P1-03 refresh exposes just this bot’s live refills, and releases them after cancellation or dispatch', () => {
  const a = { id: 'a', bot_id: bot.id, custom_etf_id: 'fund', source: 'bot', status: 'queued', action: 'BUY' }
  const b = { ...a, id: 'b', status: 'processing', is_gap_fill: true }
  const unrelated = [{ ...a, bot_id: 'other' }, { ...a, custom_etf_id: 'wrong' }, { ...a, action: 'SELL' },
    { ...a, source: 'custom_etf' }, { ...a, id: 'other' }]
  assert.deepEqual(etfBotBuyQueue(basket, [a, b, ...unrelated], queued.queued_comp_ids), [a, b])
  assert.deepEqual(etfBotBuyQueue(basket, [b]), [b])
  assert.deepEqual(etfBotBuyQueue(basket, [{ ...a, status: 'cancelled_user' }, { ...b, status: 'executed' }], ['a', 'b']), [])
  assert.deepEqual(etfBotBuyQueue(bot, [a, b], ['a', 'b']), [])
  assert.ok(isBatchQueued({ index: 1 }, [{ ...b, leg_index: 1 }]))
  assert.ok(isBatchQueued({ index: 1, etf_basket_id: 'same' }, [{ ...b, leg_index: 0, etf_basket_id: 'same' }]))
  assert.equal(isBatchQueued({ index: 2 }, [{ ...b, leg_index: 1 }]), false)
  assert.equal(isBatchQueued({ index: 1 }, []), false)
})

test('R28 S3-R27-P2-04 a mixed sale always discloses today and the next session even with a queued or partial parent', () => {
  const mixed = { t1_queued_quantity: 1000, t1_compensation: { wait_code: 't1_locked', scheduled_open_tw: '12/18 09:07' } }
  for (const [fields, expected] of [
    [{ order: { ...lot, status: 'filled' } }, /今日已成交 1,000 股/],
    [{ order: lot }, /今日已送出 1,000 股/],
    [{ status: 'submitted', quantity: 1000 }, /今日已送出 1,000 股/],
    [{ order: { ...lot, status: 'partially_filled', filled_quantity: 400 } }, /今日已成交 400 股，掛單中 600 股/],
    [{ partial_failure: true, sent_quantity: 900, failed_quantity: 100 }, /今日已送出 900 股.*未送出 100 股/],
    [{ queued: true, order: lot }, /今日已送出 1,000 股/],
    [{ queued: true, compensation: { quantity: 1000, wait_code: 'market_closed' } }, /今日已排隊 1,000 股/],
    [{ partial_failure: true, order: { ...lot, status: 'filled' }, sent_quantity: 1000, failed_quantity: 100 }, /今日已成交 1,000 股.*未送出 100 股/],
    [{ order: lot, split_orders: [lot], split_results: [{ order: lot }] }, /今日已送出 1,000 股/],
  ]) {
    const notice = sellNotice({ ...mixed, ...fields })
    assert.match(notice, expected)
    assert.match(notice, /隔日.*預約.*1,000 股.*12\/18 09:07.*取消/)
    assert.doesNotMatch(notice, /08:30|09:00|t1_locked|2,000 股/)
  }
  assert.equal(manualReceiptUnknown({ ...mixed, order: lot }, { manualSharesToVerify: 2000 }), false)
  assert.equal(manualReceiptUnknown({ ...mixed, order: lot }, { manualSharesToVerify: 2100 }), true)
})

test('R28 S3-R27-P2-04 market and limit sale fallback times apply to mixed and pure reservations, explicit times take priority', () => {
  for (const [comp, when, wrong] of [
    [{}, /次一交易日 09:00/, /08:30/],
    [{ limit_price: null }, /次一交易日 09:00/, /08:30/],
    [{ limit_price: 101 }, /次一交易日 08:30/, /09:00/],
    [{ limit_price: 101, scheduled_open_tw: '週五 09:00' }, /週五 09:00/, /08:30/],
    [{ scheduled_open_tw: '週五 08:45' }, /週五 08:45/, /08:30|09:00/],
  ]) {
    for (const fields of [
      { t1_compensation: comp, t1_queued_quantity: 1000, order: lot },
      { queued: true, compensation: { ...comp, quantity: 1000, wait_code: 't1_locked' } },
    ]) {
      const notice = sellNotice(fields)
      assert.match(notice, when)
      assert.doesNotMatch(notice, wrong)
      assert.match(notice, /預約賣出 1,000 股/)
      if (fields.queued) assert.doesNotMatch(notice, /今日已|成交|已送出/)
    }
  }
  assert.doesNotMatch(sellNotice({ order: lot, t1_queued_quantity: 0 }), /隔日|預約/)
})

test('R28 S3-NEW-P1-02 per-lot ETF outcomes override a misleading single-leg message, including nested and replay representations', () => {
  for (const rows of [{ legs: [lot, odd] }, { split_orders: [lot, odd] },
    { split_results: [{ order: lot }, { order: odd }] }, { orders: [lot, odd] }]) {
    const notice = basketNotice({ etf_basket: true, partial_failure: true, order: lot,
      message: '零股未送出', ...rows })
    assert.match(notice, /2330 已送出 1,000 股.*2330 遭拒單 100 股.*可用餘額不足.*核對.*勿重複/)
    assert.equal(notice.match(/1,000 股/g)?.length, 1)
  }
  const counters = basketNotice({ etf_basket: true, partial_failure: true, sent_quantity: 1000, failed_quantity: 100 })
  assert.match(counters, /已送出 1,000 股.*未送出 100 股/)
  const aggregate = basketNotice({ etf_basket: true, legs: [{ ...odd, quantity: 1100 }], sent_quantity: 1000 })
  assert.match(aggregate, /已送出 1,000 股.*未送出 100 股/)
  const mixed = basketNotice({ etf_basket: true, legs: [lot, { ...odd, message: 'BROKER_UNHEALTHY', retry_queued: true }] })
  assert.match(mixed, /已送出 1,000 股.*拒單 100 股.*券商連線異常.*排隊補買/)
  assert.doesNotMatch(mixed, /BROKER_|submitted|rejected|30 個交易日/)
})
