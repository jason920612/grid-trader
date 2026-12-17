// Run from frontend/: node --test tests/botInstrument.test.ts
import assert from 'node:assert/strict'
import { test } from 'node:test'
import type { BotItem, TrancheState } from '../src/types.ts'
import { getImmediateBuyTranches, getTogglePauseConfirm } from '../src/utils/botControls.ts'
import {
  estimateEtfTierValue,
  estimateTrancheRemainingCost,
  gapFillLabel,
  isBotOfInstrument,
  isEtfBotOrder,
  isLedgerRowOfInstrument,
  isOrderOfInstrument,
  isQueueRowOfInstrument,
  pickChartBot,
  stockSymbolsOfBots,
  trancheStatusLabel,
} from '../src/utils/botInstrument.ts'

test('R30 skipped ETF tranches show permanent cancellation only for zero fills', () => {
  const skipped = { status: 'skipped' as const, etf_basket_id: 'batch', filled_shares: 0 }
  for (const paper of [true, false]) {
    assert.equal(trancheStatusLabel(skipped, paper), '已取消（不自動補買）')
    assert.equal(trancheStatusLabel({ ...skipped, filled_shares: 1 }, paper), '已略過')
    assert.equal(trancheStatusLabel({ ...skipped, etf_basket_id: null }, paper), '已略過')
    assert.equal(trancheStatusLabel({ ...skipped, status: 'filled', filled_shares: 5 }, paper), '已成交')
    assert.equal(trancheStatusLabel({ ...skipped, status: 'waiting' }, paper), undefined)
  }
})

const nvdaBot = { id: 'b-nvda', symbol: 'NVDA', custom_etf_id: null, status: 'holding' as const }
const etfPaused = { id: 'b-etf1', symbol: 'USDEF', custom_etf_id: 'etf-1', status: 'paused' as const }
const etfBot = { id: 'b-etf2', symbol: 'USDEF', custom_etf_id: 'etf-1', status: 'holding' as const }
const otherEtf = { id: 'b-etf3', symbol: 'USBIO', custom_etf_id: 'etf-2', status: 'holding' as const }
const bots = [nvdaBot, etfPaused, etfBot, otherEtf]
const ETF = { symbol: 'USDEF', customEtfId: 'etf-1' }
const NVDA = { symbol: 'NVDA', customEtfId: null }

test('bots are matched by ETF id, never by ticker or constituent symbol', () => {
  assert.deepEqual(bots.filter((b) => isBotOfInstrument(b, ETF)), [etfPaused, etfBot])
  assert.deepEqual(bots.filter((b) => isBotOfInstrument(b, NVDA)), [nvdaBot])
  // A stock that happens to share the ETF ticker must not pick up the ETF's bots
  assert.deepEqual(bots.filter((b) => isBotOfInstrument(b, { symbol: 'USDEF', customEtfId: null })), [])
})

test('the chart draws the first bot that is not paused', () => {
  assert.equal(pickChartBot(bots, ETF), etfBot)
  assert.equal(pickChartBot([etfPaused], ETF), etfPaused)
  assert.equal(pickChartBot([nvdaBot], ETF), null)
})

test('an ETF ticker is never reported as a real stock by the search box', () => {
  assert.deepEqual(stockSymbolsOfBots(bots), ['NVDA'])
})

test('child orders, queue rows and cash flow of ETF bots follow the ETF', () => {
  const child = { bot_id: 'b-etf2', symbol: 'NVDA', leg_type: 'tranche' as const, etf_basket_id: 'k1' }
  const manualBasket = { bot_id: 'etf-1', symbol: 'LMT', leg_type: 'custom_etf' as const, etf_basket_id: 'k2' }
  const plain = { bot_id: 'b-nvda', symbol: 'NVDA', leg_type: 'tranche' as const }
  const foreign = { bot_id: 'b-etf3', symbol: 'NVDA', leg_type: 'tranche' as const }
  assert.equal(isOrderOfInstrument(child, ETF, bots), true)
  assert.equal(isOrderOfInstrument(manualBasket, ETF, bots), true)
  assert.equal(isOrderOfInstrument(plain, ETF, bots), false)
  assert.equal(isOrderOfInstrument(foreign, ETF, bots), false)
  // Child order of an already deleted ETF bot
  assert.equal(isOrderOfInstrument({ bot_id: 'gone', symbol: 'NVDA', custom_etf_id: 'etf-1' }, ETF, bots), true)
  // Selecting the constituent itself still lists every order of that symbol
  assert.equal(isOrderOfInstrument(child, NVDA, bots), true)
  assert.equal(isEtfBotOrder(child, []), true)
  assert.equal(isEtfBotOrder(manualBasket, bots), false)
  assert.equal(isEtfBotOrder(plain, bots), false)

  assert.equal(isQueueRowOfInstrument({ bot_id: 'gone', symbol: 'NVDA', custom_etf_id: 'etf-1' }, ETF, bots), true)
  assert.equal(isQueueRowOfInstrument({ bot_id: 'etf-1', symbol: 'NVDA' }, ETF, bots), true)
  assert.equal(isQueueRowOfInstrument({ bot_id: 'b-nvda', symbol: 'NVDA' }, ETF, bots), false)

  assert.equal(isLedgerRowOfInstrument({ bot_id: 'gone', symbol: 'USDEF' }, ETF, bots), true)
  assert.equal(isLedgerRowOfInstrument({ bot_id: 'b-nvda', symbol: 'NVDA' }, ETF, bots), false)
  assert.equal(isLedgerRowOfInstrument({ bot_id: 'b-nvda', symbol: 'NVDA' }, NVDA, bots), true)
})

const leg = (symbol: string, est_price: number, planned_shares: number, filled_shares = 0) => ({
  symbol,
  name_zh: '',
  target_weight_pct: 50,
  est_price,
  est_cost_usd: est_price * planned_shares,
  planned_shares,
  filled_shares,
  filled_value_usd: est_price * filled_shares,
  attempts: 0,
  last_error: '',
  halt_reason: '',
  user_hold_date: null,
})

test('ETF money is summed per constituent, never shares x NAV', () => {
  const batch = {
    allocated_usd: 1000,
    planned_shares: 5,
    filled_shares: 1,
    etf_legs: [leg('LMT', 400, 2, 1), leg('RTX', 100, 3)],
  }
  assert.equal(estimateTrancheRemainingCost(batch, 98, true), 700)
  assert.equal(estimateTrancheRemainingCost(batch, 98, false), 392)
  assert.equal(estimateTrancheRemainingCost({ ...batch, etf_legs: [] }, 98, true), 800)
  assert.equal(estimateTrancheRemainingCost({ ...batch, planned_shares: 0, etf_legs: [] }, 98, true), 0)
})

test('take-profit proceeds scale the cost basis by target NAV over average NAV', () => {
  const tiers = [
    { tier: 1, status: 'waiting' as const, sell_ratio_pct: 50, target_price: 120 },
    { tier: 2, status: 'waiting' as const, sell_ratio_pct: 50, target_price: 130 },
  ]
  assert.equal(estimateEtfTierValue(tiers[0], tiers, 1000, 100), 600)
  const afterTp1 = [{ ...tiers[0], status: 'filled' as const, etf_legs: [leg('LMT', 400, 1, 1)] }, tiers[1]]
  assert.equal(estimateEtfTierValue(afterTp1[0], afterTp1, 500, 100), 400)
  assert.equal(estimateEtfTierValue(afterTp1[1], afterTp1, 500, 100), 650)
  assert.equal(estimateEtfTierValue(tiers[0], tiers, 0, 0), null)
})

test('the resume forecast names the right batch and amount for ETF and ordinary bots', () => {
  const tranche = {
    index: 1,
    status: 'waiting',
    trigger_price: 100,
    planned_shares: 5,
    filled_shares: 0,
    allocated_usd: 1200,
    etf_legs: [leg('LMT', 400, 2), leg('RTX', 100, 3)],
  } as unknown as TrancheState
  const bot = {
    ...etfBot,
    name: 'USDEF 寬網格',
    anchor_mode: 'deep_dip',
    current_price: 98,
    tranches: [tranche],
  } as unknown as BotItem
  assert.deepEqual(getImmediateBuyTranches(bot), [tranche])
  const etfText = getTogglePauseConfirm(bot, false, 'TWD')?.message || ''
  assert.match(etfText, /NAV 98\.00/)
  assert.match(etfText, /NT\$1,100/)
  const stockText = getTogglePauseConfirm({ ...bot, custom_etf_id: null }, false, 'USD')?.message || ''
  assert.match(stockText, /\$98\.00/)
  assert.match(stockText, /\$490\.00/)
  assert.deepEqual(getImmediateBuyTranches({ ...bot, current_price: null }), [])
})

test('gap refills are labelled with the attempt that is waiting', () => {
  assert.equal(gapFillLabel({ is_gap_fill: true, retry_count: 0, status: 'queued' }), '缺口補單 (第 1 次)')
  assert.equal(gapFillLabel({ is_gap_fill: true, retry_count: 2, status: 'queued' }), '缺口補單 (第 3 次)')
  assert.equal(gapFillLabel({ is_gap_fill: true, retry_count: 2, status: 'executed' }), '缺口補單 (第 2 次)')
  assert.equal(gapFillLabel({ is_gap_fill: false, retry_count: 0, status: 'queued' }), null)
})
