import assert from 'node:assert/strict'
import { test } from 'node:test'
import { accountProtection, liveNetWorth } from '../src/utils/cashDisplay.ts'
import { etfQueuePlan, etfTifOptions, twEtfQueueHint } from '../src/utils/etfTif.ts'
import { etfCancelOutcome, etfTradeControls } from '../src/utils/etfTradeControls.ts'
import { orderNotice } from '../src/utils/orderNotice.ts'
import { mockStorage } from './mockStorage.ts'

const intraday = { is_rth: true, can_execute_rth_now: true }

test('R23-P2-02 confirmed open ETF orders allow emergency SELL, with conservative legacy fallback', () => {
  const etf = { needs_review_count: 0, has_pending_resume: true }
  const confirmed = { open_orders_count: 1, has_pending_resume: true, has_unclear_orders: false }
  const sell = etfTradeControls('SELL', etf, confirmed, [])
  assert.ok(sell.allowed && !sell.sellBlock)
  assert.equal(etfTradeControls('REBALANCE', etf, confirmed, []).allowed, false)
  const legacy = { open_orders_count: 1 }
  assert.ok(etfTradeControls('SELL', { ...etf, has_unclear_orders: false }, legacy, []).allowed)
  for (const blocked of [
    etfTradeControls('SELL', etf, legacy, []),
    etfTradeControls('SELL', etf, { ...confirmed, has_unclear_orders: true }, []),
    etfTradeControls('SELL', { ...etf, needs_review_count: 1 }, confirmed, []),
    etfTradeControls('SELL', etf, confirmed, [{ action: 'BUY', status: 'queued' }]),
    etfTradeControls('SELL', etf, confirmed, [{ action: 'SELL', status: 'processing' }]),
  ]) {
    assert.equal(blocked.allowed, false)
    assert.ok(blocked.sellBlock)
  }
})

test('R23-P2-02 standalone resume or preview-only compensation exposes a usable cancel control', () => {
  const etf = { needs_review_count: 0 }
  const preview = { open_orders_count: 0 }
  for (const controls of [
    etfTradeControls('BUY', { ...etf, has_pending_resume: true }, null, []),
    etfTradeControls('SELL', etf, { ...preview, has_pending_resume: true }, []),
    etfTradeControls('SELL', etf, { ...preview, queued_comps_count: 1 }, []),
    etfTradeControls('BUY', etf, preview, [{ action: 'BUY', status: 'queued' }]),
  ]) assert.ok(controls.showCancel && controls.canCancel)
  assert.equal(etfTradeControls('BUY', etf, preview, []).showCancel, false)
  const processing = etfTradeControls('SELL', etf, preview, [{ action: 'BUY', status: 'processing' }])
  assert.ok(processing.showCancel && !processing.canCancel)
})

test('R28 S3-R27-P2-01 an unsubmitted remainder can be stopped even if the broker order still needs review', () => {
  const etf = { needs_review_count: 1, has_unclear_orders: true, has_cancellable_remainder: true }
  const preview = { open_orders_count: 1, queued_comps_count: 0, has_pending_resume: false }
  for (const controls of [
    etfTradeControls('SELL', etf, null, []),
    etfTradeControls('SELL', etf, { ...preview, has_cancellable_remainder: false }, []),
    etfTradeControls('SELL', { ...etf, has_cancellable_remainder: false }, { ...preview, has_cancellable_remainder: true }, []),
  ]) {
    assert.ok(controls.hasRem && controls.showCancel && controls.canCancel)
    assert.equal(controls.allowed, false)
    assert.equal(controls.queued, 0)
  }
  const refreshed = etfTradeControls('SELL', { ...etf, has_cancellable_remainder: false }, preview, [])
  assert.ok(!refreshed.showCancel && !refreshed.canCancel)
  assert.ok(etfTradeControls('SELL', { ...etf, needs_review_count: 0, has_unclear_orders: false }, preview, []).allowed)
})

test('R28 S3-R27-P2-01 cancellation does not count stopped remainders twice or certify the broker order', () => {
  for (const response of [{}, { cancelled: 2 }, { cancelled_count: 0, cancelled: 2, has_pending_resume: false }]) {
    const outcome = etfCancelOutcome({ ...response, cancelled_remainder_count: 2 }, 'fund')
    assert.ok(outcome.changed && !outcome.checkRetirement)
    assert.match(outcome.message, /已中止 2 筆待核對委託的餘股續送。.*已送出的委託不會一併撤銷/)
    assert.doesNotMatch(outcome.message, /未取消任何|已取消 2|已取消原續送/)
  }
  const all = etfCancelOutcome({ cancelled: 4, cancelled_count: 1, resume_cancelled: true, cancelled_remainder_count: 2 }, 'fund')
  assert.ok(all.changed && all.checkRetirement)
  assert.match(all.message, /已取消原續送計畫.*已中止 2 筆.*已取消 1 筆預約/)
  assert.doesNotMatch(all.message, /已取消 4/)
  assert.equal(etfCancelOutcome({ cancelled_remainder_count: 0 }, 'fund').changed, false)
  for (const n of [-1, 1.2, NaN]) assert.throws(() => etfCancelOutcome({ cancelled_remainder_count: n }, 'fund'))
})

test('R28 S3-R27-P2-01 both cancel routes work, with no second POST on an ambiguous failure', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const calls = []
  let status = 404
  t.mock.method(globalThis, 'fetch', async (url, init) => {
    assert.equal(init.method, 'POST')
    calls.push(url)
    return url.endsWith('/cancel-comps')
      ? Response.json({ etf_id: 'fund', cancelled: 1, cancelled_remainder_count: 1 })
      : Response.json({ detail: '無法取消' }, { status })
  })
  assert.ok((await api.cancelCustomETFCompensations('fund', 'paper')).outcome.changed)
  assert.equal(calls.length, 2)
  assert.ok(calls[1].endsWith('/api/custom-etfs/fund/cancel-comps'))
  status = 503
  await assert.rejects(api.cancelCustomETFCompensations('fund', 'paper'))
  assert.equal(calls.length, 3)
})

const common = { action: 'BUY', planned_shares: 1000, tw_legs: [{ order_lot: 'Common', quantity: 1000 }] }
const plan = { executable_legs_count: 2, legs: [common, { action: 'SELL', planned_shares: 2000 },
  { action: 'HOLD', planned_shares: 0 }] }

test('R22-P2-12 TW ETF IOC and FOK require an executable board-lot basket and an eligible session', () => {
  assert.deepEqual(etfTifOptions(true, intraday, plan), ['ROD', 'IOC', 'FOK'])
  assert.deepEqual(etfTifOptions(false, undefined, null), ['DAY', 'ATC'])
  for (const session of [undefined, { ...intraday, is_rth: false }, { ...intraday, can_execute_rth_now: false },
    { ...intraday, is_closing_auction: true }]) {
    assert.deepEqual(etfTifOptions(true, session, plan), ['ROD'])
  }
  for (const preview of [null, { ...plan, executable_legs_count: 3 },
    { executable_legs_count: 0, legs: [] }, { executable_legs_count: 1, legs: [{ ...common, planned_shares: 1500 }] },
    { executable_legs_count: 2, legs: [{ action: 'BUY', planned_shares: 400 }, { action: 'BUY', planned_shares: 600 }] },
    { executable_legs_count: 1, legs: [{ ...common, tw_legs: [
      { order_lot: 'IntradayOdd', quantity: 500 }, { order_lot: 'IntradayOdd', quantity: 500 },
    ] }] },
  ]) {
    assert.deepEqual(etfTifOptions(true, intraday, preview), ['ROD'])
    assert.deepEqual(etfTifOptions(true, { ...intraday, is_preopen_auction: true }, preview, true), ['ROD'])
  }
})

test('R24-P2-02 TW board lots offer pre-open and scheduled IOC/FOK for 09:00, independently of ROD at 08:30', () => {
  const offHours = { is_rth: false, can_execute_rth_now: false }
  const options = ['ROD', 'IOC', 'FOK']
  for (const session of [intraday, offHours]) {
    assert.deepEqual(etfTifOptions(true, { ...session, is_preopen_auction: true }, plan), options)
    assert.deepEqual(etfTifOptions(true, session, { ...plan, will_queue_for_open: true }), options)
    assert.deepEqual(etfTifOptions(true, session, plan, true), options)
  }
  assert.deepEqual(etfTifOptions(true, { ...intraday, is_closing_auction: true }, plan, true), ['ROD'])
  assert.deepEqual(etfTifOptions(false, offHours, plan, true), ['DAY', 'ATC'])
  assert.match(twEtfQueueHint, /ROD.*08:30.*IOC.*FOK.*09:00.*開盤/)
  for (const tif of ['IOC', 'FOK']) {
    const preopen = etfQueuePlan(tif, false, true, { tif: 'ROD', scheduled_open_tw: '今日 08:30' }, '明日 08:30')
    assert.ok(preopen.willQueueForOpen && preopen.immediate)
    assert.equal(preopen.opening, '今日 09:00')
    const scheduled = etfQueuePlan(tif, false, false, { tif, will_queue_for_open: true, scheduled_open_tw: '12/21 09:00' })
    assert.ok(scheduled.willQueueForOpen)
    assert.equal(scheduled.opening, '12/21 09:00')
    assert.equal(etfQueuePlan(tif, true, false, null, '明日 08:30').opening, '明日 09:00')
    assert.equal(etfQueuePlan(tif, false, false).willQueueForOpen, false)
  }
  assert.equal(etfQueuePlan('ROD', false, true).willQueueForOpen, false)
  assert.equal(etfQueuePlan('ROD', true, false, null, '明日 08:30').opening, '明日 08:30')
})

test('D09-P2-2 emergency stop and unverified lock state take priority over background protection', () => {
  const account = { is_monitored_in_background: true, kill_switch: false }
  assert.equal(accountProtection(account), '背景保護中')
  assert.equal(accountProtection({ ...account, is_monitored_in_background: false }), null)
  assert.equal(accountProtection({ ...account, kill_switch: true }), '急停中')
  assert.equal(accountProtection({ ...account, kill_switch_state: 'on' }), '急停中')
  assert.match(accountProtection({ ...account, kill_switch: true, kill_switch_in_memory_only: true }), /急停中.*記憶體/)
  assert.equal(accountProtection({ ...account, kill_switch_unknown: true }), '急停狀態未知')
  assert.equal(accountProtection({ ...account, kill_switch_state: 'unknown' }), '急停狀態未知')
})

test('D11-P2-3 wallet fallback uses native TWD once and never substitutes paper balances or re-converts a global USD total', () => {
  assert.deepEqual(liveNetWorth(null, 326500, true, true, 32.65), { usd: 10000, twd: 326500 })
  assert.deepEqual(liveNetWorth(null, -32000, true, true, 32), { usd: -1000, twd: -32000 })
  assert.deepEqual(liveNetWorth(null, 10000, true, false, 32), { usd: 10000, twd: 320000 })
  assert.deepEqual(liveNetWorth(null, 320000, false, true, 32), { usd: null, twd: null })
  assert.equal(liveNetWorth(null, 320000, true, true, 0).usd, null)
  assert.deepEqual(liveNetWorth({ total_net_worth_usd: 5000, total_net_worth_twd: 160000 }, 320000, true, true, 32),
    { usd: 5000, twd: 160000 })
  assert.equal(liveNetWorth({ total_net_worth_usd: null }, 320000, true, true, 32).usd, null)
})

test('D11-P2-2 mixed Chinese and broker exceptions retain the financial context and recovery action', () => {
  for (const detail of [
    'HTTP 502 Bad Gateway', 'settlements() failed: connection reset by peer',
    'std::runtime_error: upstream transport closed', 'rpc error: code = Unavailable desc = socket hang up',
    'requests.exceptions.ReadTimeout: HTTPSConnectionPool(host="broker.invalid"): Read timed out.',
    '502 Server Error: Bad Gateway for url: https://broker.invalid/list_all_trades',
    'post_snap gen=12, t0_debit_unconfirmed', 'get_account_balance: unexpected EOF',
  ]) {
    const message = orderNotice(`券商餘額差額 NT$1,250.50，原因：${detail}；已保留帳本，下輪自動重查。`)
    assert.match(message, /券商餘額差額 NT\$1,250.50.*已保留帳本，下輪自動重查/)
    assert.doesNotMatch(message.replace('NT$', ''), /[a-zA-Z_]|https?:|::/)
  }
  assert.match(orderNotice('無法取得券商委託紀錄（Read timed out）'), /委託紀錄（連線逾時）/)
  assert.equal(orderNotice('請核對 BRK.B、AAPL 的 T+2 交割款 NT$1,234.00。'), '請核對 BRK.B、AAPL 的 T+2 交割款 NT$1,234.00。')
})

test('D11-P2-2 API errors and successful balance warnings are cleaned after outcome classification', async t => {
  mockStorage(t)
  const { api } = await import('../src/api.ts')
  const message = '券商查詢失敗（Connection reset by peer），下輪自動核對。'
  let response = Response.json({ detail: message }, { status: 502 })
  t.mock.method(globalThis, 'fetch', async () => response)
  await assert.rejects(api.syncBrokerBalance('paper_tw'), { status: 502, message: /券商查詢失敗（連線中斷），下輪自動核對/ })
  response = Response.json({ message, broker: { message }, reconciliation: { message, status: 'unverified' } })
  const result = await api.getDashboard()
  assert.equal(result.reconciliation.status, 'unverified')
  for (const row of [result, result.broker, result.reconciliation]) {
    assert.equal(row.message, '券商查詢失敗（連線中斷），下輪自動核對。')
  }
  response = Response.json({ detail: '券商送單異常（rpc timeout at broker.submit_order）' }, { status: 400 })
  await assert.rejects(api.manualOrder('test', 'BUY', 1, 'paper', 'synthetic-key'), error => {
    assert.equal(error.orderOutcome, 'unknown')
    assert.match(error.message, /結果不明.*逾時.*勿重複送單/)
    assert.doesNotMatch(error.message, /rpc|timeout|submit_order/)
    return true
  })
})
