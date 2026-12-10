// Run from frontend/: node --test tests/globalLiveBreakdown.test.ts
import assert from 'node:assert/strict'
import { test } from 'node:test'
import type { GlobalLiveAccountBreakdown } from '../src/types.ts'
import {
  accountSplit,
  isPendingActivation,
  liveAccountBadges,
  maskedAltNetWorth,
  maskedMoney,
  maskedReadError,
  maskedShare,
  maskedUsdAggregate,
  pendingHint,
  shareBarWidth,
  sortLiveAccounts,
} from '../src/utils/globalLiveBreakdown.ts'

const tw: GlobalLiveAccountBreakdown = {
  account_id: 'shioaji_tw_live',
  label: '永豐台股實盤',
  market: 'TW',
  currency: 'TWD',
  connected: true,
  has_credentials: true,
  balance_unconfirmed: false,
  valuation_uses_cost_fallback: false,
  valuation_stale: false,
  valuation_incomplete: false,
  kill_switch: false,
  kill_switch_unknown: false,
  summary_error: null,
  net_worth_native: 320_000,
  holdings_value_native: 100_000,
  broker_cash_native: 200_000,
  emergency_cash_native: 0,
  skimmed_cash_pool_native: 20_000,
  sgov_parked_native: 0,
  net_worth_usd: 10_000,
  net_worth_twd: 320_000,
  holdings_value_usd: 3_125,
  broker_cash_usd: 6_250,
  emergency_cash_usd: 0,
  skimmed_cash_pool_usd: 625,
  sgov_parked_usd: 0,
  share_pct: 100,
  positions_count: 2,
  active_bots_count: 1,
  open_orders_count: 0,
}

const usPending: GlobalLiveAccountBreakdown = {
  ...tw,
  account_id: 'shioaji_live',
  label: '永豐美股實盤',
  market: 'US',
  currency: 'USD',
  connected: false,
  has_credentials: false,
  balance_unconfirmed: true,
  net_worth_native: 0,
  holdings_value_native: 0,
  broker_cash_native: 0,
  skimmed_cash_pool_native: 0,
  net_worth_usd: 0,
  net_worth_twd: 0,
  share_pct: 0,
  positions_count: 0,
  active_bots_count: 0,
}

const usFunded: GlobalLiveAccountBreakdown = {
  ...usPending,
  connected: true,
  has_credentials: true,
  balance_unconfirmed: false,
  net_worth_native: 25_000.5,
  broker_cash_native: 25_000.5,
  net_worth_usd: 25_000.5,
  net_worth_twd: 800_016,
  share_pct: 71.4,
}

const unreadable: GlobalLiveAccountBreakdown = {
  ...usPending,
  summary_error: '帳本讀取逾時',
  net_worth_native: null,
  net_worth_usd: null,
  net_worth_twd: null,
  share_pct: null,
  positions_count: null,
}

const texts = (a: GlobalLiveAccountBreakdown) => liveAccountBadges(a).map((b) => b.text)

test('accounts are ordered by USD net worth, not by native amount', () => {
  // NT$320,000 is the bigger number but worth less than $25,000.50
  const input = [tw, usFunded]
  assert.deepEqual(sortLiveAccounts(input), [usFunded, tw])
  assert.deepEqual(input, [tw, usFunded], 'input must not be mutated')
  assert.deepEqual(sortLiveAccounts([usPending, tw]), [tw, usPending])
})

test('an unreadable account is listed first', () => {
  assert.deepEqual(sortLiveAccounts([tw, unreadable]), [unreadable, tw])
})

test('TW amounts use NT$, US amounts use $, each with the other currency as the converted value', () => {
  assert.equal(maskedMoney(tw.net_worth_native, tw.currency, false), 'NT$320,000')
  assert.equal(maskedAltNetWorth(tw, false), '$10,000')
  assert.equal(maskedMoney(usFunded.net_worth_native, usFunded.currency, false), '$25,000.50')
  assert.equal(maskedAltNetWorth(usFunded, false), 'NT$800,016')
  assert.deepEqual(maskedUsdAggregate(1_000, 32, false), { twd: 'NT$32,000', usd: '$1,000' })
})

test('hideBalance masks every amount, the share and the bar length', () => {
  for (const acct of [tw, usFunded, usPending, unreadable]) {
    assert.equal(maskedAltNetWorth(acct, true), '****')
    for (const part of accountSplit(acct)) {
      assert.equal(maskedMoney(part.value, acct.currency, true), '****')
    }
    assert.equal(maskedShare(acct.share_pct, true), '--%')
    assert.equal(shareBarWidth(acct.share_pct, true), 0)
  }
  assert.deepEqual(maskedUsdAggregate(1_000, 32, true), { twd: '****', usd: '****' })
  assert.deepEqual(maskedUsdAggregate(null, 32, true), { twd: '****', usd: '****' })
})

test('a read error that quotes ledger content is hidden with the amounts', () => {
  const acct = { ...unreadable, summary_error: "input_value='{shares: 640, avg_cost: 1000'" }
  assert.match(maskedReadError(acct, false), /640/)
  assert.doesNotMatch(maskedReadError(acct, true), /\d/)
  assert.equal(maskedReadError({ ...unreadable, summary_error: null }, false), '實盤帳本淨值無法讀取')
})

test('unknown amounts are a dash, never zero', () => {
  assert.equal(maskedMoney(null, 'TWD', false), '—')
  assert.equal(maskedAltNetWorth(unreadable, false), '—')
  assert.deepEqual(maskedUsdAggregate(null, 32, false), { twd: '—', usd: '—' })
  assert.equal(maskedShare(null, false), '—')
  assert.equal(maskedShare(0, false), '0.0%')
})

test('the share bar stays inside its track', () => {
  assert.equal(shareBarWidth(71.4, false), 71.4)
  assert.equal(shareBarWidth(130, false), 100)
  assert.equal(shareBarWidth(-30, false), 0)
  assert.equal(shareBarWidth(null, false), 0)
})

test('status badges', () => {
  assert.deepEqual(texts(tw), ['已連線'])
  assert.deepEqual(texts({ ...tw, kill_switch: true }), ['急停中', '已連線'])
  assert.deepEqual(texts({ ...tw, connected: false, balance_unconfirmed: true }), ['未連線', '未確認餘額'])
  assert.deepEqual(texts({ ...tw, valuation_incomplete: true }), ['已連線', '部分持倉異常'])
  // Placeholder flags of an unreadable ledger must not be shown as "no API key"
  assert.deepEqual(texts(unreadable), ['讀取異常'])
  assert.deepEqual(texts({ ...unreadable, kill_switch: true }), ['讀取異常', '急停中'])
  assert.deepEqual(texts({ ...unreadable, kill_switch_unknown: true }), ['讀取異常', '急停狀態未知'])
})

test('an account that is not activated yet gets one quiet badge and a hint', () => {
  assert.equal(isPendingActivation(usPending), true)
  assert.deepEqual(liveAccountBadges(usPending), [{ text: '未設金鑰・待開通', tone: 'muted' }])
  assert.match(pendingHint(usPending) ?? '', /^待開通/)
  assert.match(pendingHint({ ...usPending, has_credentials: true }) ?? '', /^尚未同步/)
  assert.equal(maskedMoney(usPending.net_worth_native, 'USD', false), '$0.00')
})

test('money, holdings, a connection or a read error end the pending state', () => {
  assert.equal(isPendingActivation({ ...usPending, net_worth_native: 5 }), false)
  assert.equal(isPendingActivation({ ...usPending, positions_count: 1 }), false)
  assert.equal(isPendingActivation({ ...usPending, connected: true }), false)
  assert.equal(isPendingActivation(unreadable), false)
  assert.equal(pendingHint(tw), null)
  // Unconfirmed money without API keys is still flagged
  assert.deepEqual(texts({ ...usPending, net_worth_native: 5 }), ['未設金鑰', '未確認餘額'])
})

test('empty pools are left out of the split, cash and holdings never are', () => {
  assert.deepEqual(accountSplit(tw).map((p) => p.label), ['可用現金', '持倉市值', '抽水池'])
  assert.deepEqual(accountSplit(usPending).map((p) => p.label), ['可用現金', '持倉市值'])
  assert.deepEqual(
    accountSplit({ ...usFunded, emergency_cash_native: 1, sgov_parked_native: 1 }).map((p) => p.label),
    ['可用現金', '持倉市值', '預備金', 'SGOV 停泊']
  )
})
