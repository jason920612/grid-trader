// Run from frontend/: node --test tests/marketSemantics.test.ts
// Shared market copy never crosses markets (TW vs US) or account kinds (paper / SinoPac simulation / live / IBKR).
import assert from 'node:assert/strict'
import { test } from 'node:test'
import type { BrokerType, MarketType } from '../src/types.ts'
import { getCorporateActionResumeConfirm } from '../src/utils/botControls.ts'
import { compStatusLabel, queueHintText, waitCodeLabel } from '../src/utils/compStatus.ts'
import {
  ACCOUNT_SHORT_LABEL,
  accountShortLabel,
  botExecutionRule,
  brokerAppName,
  brokerWord,
  cashCurrencyZh,
  cashPoolLabel,
  nextExecutionFallback,
  offHoursActionSuffix,
  orderCheckPlace,
  orderCheckPlaceForAccounts,
  queuedExecution,
  sessionTradingLabel,
  settlementLabel,
  tickerExamples,
  waitingBuyLabel,
} from '../src/utils/marketCopy.ts'

const TW_ACCOUNTS: BrokerType[] = ['paper_tw', 'shioaji_tw_sim', 'shioaji_tw_live']
const US_ACCOUNTS: BrokerType[] = ['paper', 'shioaji_sim', 'shioaji_live', 'ibkr']

const US_ONLY = [
  '美股', '美東', 'NYSE', 'NASDAQ', '複委託', '美元', '美金', '夜盤', '09:30', '16:00', '21:30', '22:30', '觸價', '緩衝', '09:02',
]
const US_ONLY_RE = [/(?<!NT)\$\s?[-+]?\d/, /(?<![A-Za-z])(ET|RTH|SEC|TAF|USD|DAY|NVDA|SMH|VOO|QQQ|QQQM|AAPL|TSLA|SPY|SOXX|GRID)(?![A-Za-z])/]
const TW_ONLY = ['台股', '證交所', 'TWSE', 'TPEx', '零股', '整股', '漲跌停', '漲停', '跌停', '08:30', '13:30', 'T+2', '台幣', 'NT$', '處置股', '集合競價']
const TW_ONLY_RE = [/(?<![A-Za-z])(ROD|TWD)(?![A-Za-z])/, /(?<!\d)(2330|0050|006208|00878)(?!\d)/]

function wrongMarketHits(text: string, market: MarketType): string[] {
  if (market === 'TW') return [...US_ONLY.filter((w) => text.includes(w)), ...US_ONLY_RE.filter((r) => r.test(text)).map(String)]
  return [...TW_ONLY.filter((w) => text.includes(w)), ...TW_ONLY_RE.filter((r) => r.test(text)).map(String)]
}

function assertSpeaks(market: MarketType, texts: string[]): void {
  for (const t of texts) assert.deepEqual(wrongMarketHits(t, market), [], `${market} text crosses markets: ${t}`)
}

function marketCopy(market: MarketType): string[] {
  return [
    tickerExamples(market),
    botExecutionRule(market),
    queuedExecution(market),
    queuedExecution(market, { isPaper: true }),
    nextExecutionFallback(market),
    sessionTradingLabel(market),
    sessionTradingLabel(market, { is_preopen_auction: true }),
    sessionTradingLabel(market, { is_closing_auction: true }),
    offHoursActionSuffix(market),
    waitingBuyLabel(market),
    cashCurrencyZh(market),
    settlementLabel(market),
    waitCodeLabel('market_closed', market),
    queueHintText({ scheduled_open_tw: '' }, '', market),
    queueHintText({ scheduled_open_tw: '' }, nextExecutionFallback(market), market),
  ]
}

test('every shared market helper speaks only its own market', () => {
  assertSpeaks('TW', marketCopy('TW'))
  assertSpeaks('US', marketCopy('US'))
})

test('TW rests real ROD orders from 08:30; US waits for the software touch (A5 split)', () => {
  assert.match(botExecutionRule('TW'), /08:30 起.*ROD/)
  assert.match(botExecutionRule('TW'), /整股＋零股一次送齊/)
  assert.doesNotMatch(botExecutionRule('TW'), /觸價|不會預先掛單|緩衝|09:02/)
  assert.match(botExecutionRule('US'), /觸價/)
  assert.doesNotMatch(botExecutionRule('US'), /08:30|ROD|收盤.*過期/)
  assert.match(queuedExecution('TW'), /^08:30 起掛出真實 ROD/)
  assert.match(queuedExecution('US'), /美股開盤緩衝後/)
  assert.equal(waitCodeLabel('market_closed', 'TW'), '盤外排隊 · 08:30 起自動掛出 ROD')
  assert.match(waitCodeLabel('market_closed', 'US'), /美股開盤後/)
  assert.equal(botExecutionRule('TW', { isEtf: true }), botExecutionRule('US', { isEtf: true }))
})

test('ticker examples and fallbacks follow the market', () => {
  assert.equal(tickerExamples('TW'), '0050 / 006208 / 2330')
  assert.equal(tickerExamples('US'), 'SMH / GRID / QQQM')
  assert.equal(nextExecutionFallback('TW'), '次一交易日 08:30')
  assert.equal(nextExecutionFallback('US'), '下次美股開盤')
  assert.equal(sessionTradingLabel('TW', { is_preopen_auction: true }), '台股盤前集合競價')
  assert.equal(sessionTradingLabel('US', { is_preopen_auction: true }), '美股正規盤中')
})

test('paper never claims a broker or real orders; simulation never claims a real settlement account', () => {
  for (const id of ['paper', 'paper_tw'] as BrokerType[]) {
    assert.equal(brokerWord(id), '模擬撮合')
    assert.equal(brokerAppName(id), '')
    assert.equal(orderCheckPlace(id), '歷史委託')
    assert.equal(cashPoolLabel(id), '模擬交割戶')
  }
  assert.match(queuedExecution('TW', { isPaper: true }), /模擬 ROD/)
  assert.doesNotMatch(queuedExecution('TW', { isPaper: true }), /真實/)
  assert.equal(compStatusLabel('executed', '', { isPaper: true }), '已送出模擬委託（未成交每日續掛）')
  assert.equal(compStatusLabel('executed', ''), '已送出真實委託（未成交每日續掛）')
  assert.match(compStatusLabel('resting_limit', '', { isPaper: true }), /模擬限價單/)
  for (const id of ['shioaji_sim', 'shioaji_tw_sim'] as BrokerType[]) {
    assert.equal(cashPoolLabel(id), '模擬交割戶')
    assert.equal(orderCheckPlace(id), '歷史委託') // the SinoPac app never shows simulation orders
  }
  for (const id of ['shioaji_live', 'shioaji_tw_live'] as BrokerType[]) {
    assert.equal(cashPoolLabel(id), '交割戶')
    assert.equal(orderCheckPlace(id), '歷史委託與永豐大戶投 App')
  }
})

test('IBKR never mentions SinoPac', () => {
  for (const t of [brokerAppName('ibkr'), orderCheckPlace('ibkr'), accountShortLabel('ibkr'), brokerWord('ibkr')]) {
    assert.doesNotMatch(t, /永豐|複委託|Shioaji|大戶投/)
  }
  assert.equal(orderCheckPlaceForAccounts(['ibkr', 'paper']), '「歷史委託」與IBKR 交易平台')
  assert.equal(orderCheckPlaceForAccounts(['paper', 'shioaji_sim']), '「歷史委託」')
  assert.equal(orderCheckPlaceForAccounts(['shioaji_live', 'ibkr']), '「歷史委託」與永豐大戶投 App／IBKR 交易平台')
})

test('account labels are human, never raw ids, and name their own market', () => {
  for (const id of TW_ACCOUNTS) {
    assert.match(accountShortLabel(id), /台股/)
    assertSpeaks('TW', [accountShortLabel(id)])
  }
  for (const id of US_ACCOUNTS) {
    assert.match(accountShortLabel(id), /美股/)
    assertSpeaks('US', [accountShortLabel(id)])
  }
  assert.equal(Object.keys(ACCOUNT_SHORT_LABEL).length, TW_ACCOUNTS.length + US_ACCOUNTS.length)
  for (const v of Object.values(ACCOUNT_SHORT_LABEL)) assert.doesNotMatch(v, /_/)
})

test('corporate-action resume confirmation names the paper ledger on paper accounts', () => {
  const bot = {
    symbol: '2330', is_paused: true, status: 'paused' as const, buy_paused: false, pause_reason: 'corporate_action',
    buy_pause_reason: null, corporate_action_note: '',
  }
  assert.match(getCorporateActionResumeConfirm(bot, 'resume', true)?.message ?? '', /模擬帳本庫存/)
  assert.match(getCorporateActionResumeConfirm(bot, 'resume')?.message ?? '', /券商庫存/)
})
