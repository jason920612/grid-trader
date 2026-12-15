// Run from frontend/: node --test --experimental-strip-types tests/cashDisplay.test.ts
// Regression tests for 2026-12-15 D11 findings: P1-05, D11-P2-01, D11-P2-03, D11-P3-01.
import assert from 'node:assert/strict'
import { test } from 'node:test'
import {
  formatMonitorStatusZh,
  isTwT0UnconfirmedError,
  resolveEffectiveFreeCash,
  resolveVerifiedBrokerNetCash,
  shouldShowDeficitAckShortcut,
  shouldShowTwT0ConfirmAction,
} from '../src/utils/cashDisplay.ts'

test('P1-05: TW T=0 confirm action shows whenever tw_t0_debit_unconfirmed is true (even pre-10:00 matched)', () => {
  assert.equal(shouldShowTwT0ConfirmAction(true, { tw_t0_debit_unconfirmed: true }), true)
  assert.equal(shouldShowTwT0ConfirmAction(true, { tw_t0_debit_unconfirmed: false }), false)
  assert.equal(shouldShowTwT0ConfirmAction(false, { tw_t0_debit_unconfirmed: true }), false)
  assert.equal(shouldShowTwT0ConfirmAction(true, null), false)
  assert.equal(
    isTwT0UnconfirmedError(
      '今日台股 T+2 到期交割款尚待確認銀行是否已扣款／入帳（可點選「確認今日交割已完成並同步」立即解除）'
    ),
    true
  )
  assert.equal(isTwT0UnconfirmedError('券商尚未連線'), false)
})

test('D11-P2-01: effective free cash returns 0 when blocked and never falls back to raw buying power when unverified', () => {
  assert.equal(
    resolveEffectiveFreeCash({
      brokerCashUsd: 10000,
      stagedBuyReservedUsd: 1000,
      effectiveFreeCashUsd: 8500,
      cashBlockActive: true,
    }),
    0
  )
  assert.equal(
    resolveEffectiveFreeCash({
      brokerCashUsd: 10000,
      stagedBuyReservedUsd: 1000,
      effectiveFreeCashUsd: 8500,
      cashBlockActive: false,
    }),
    8500
  )
  assert.equal(
    resolveEffectiveFreeCash({
      brokerCashUsd: 10000,
      stagedBuyReservedUsd: 2500,
      effectiveFreeCashUsd: null,
      cashBlockActive: false,
    }),
    7500
  )
  assert.equal(resolveVerifiedBrokerNetCash({ status: 'unverified', effective_broker_cash_usd: 50000 }), null)
  assert.equal(resolveVerifiedBrokerNetCash({ status: 'unsupported', effective_broker_cash_usd: 50000 }), null)
  assert.equal(resolveVerifiedBrokerNetCash({ status: 'matched', effective_broker_cash_usd: 50000 }), 50000)
})

test('D11-P2-03: monitor status tokens map to Traditional Chinese without raw English leaks', () => {
  assert.equal(formatMonitorStatusZh('degraded'), '連線降級（自動重連中）')
  assert.equal(formatMonitorStatusZh('disconnected'), '尚未連線')
  assert.equal(formatMonitorStatusZh('stale'), '監控回報逾時')
  assert.equal(formatMonitorStatusZh('error'), '監控異常')
  assert.equal(formatMonitorStatusZh('healthy'), '正常')
  assert.doesNotMatch(formatMonitorStatusZh('unexpected_token'), /[a-z]/i)
})

test('P1-05 & D11-P3-01: deficit ack shortcut uses anti_default_block_code cash_mismatch or negative mismatch', () => {
  assert.equal(
    shouldShowDeficitAckShortcut({ isLive: true, antiDefaultBlockCode: 'cash_mismatch' }),
    true
  )
  assert.equal(
    shouldShowDeficitAckShortcut({ isLive: false, antiDefaultBlockCode: 'cash_mismatch' }),
    false
  )
  assert.equal(
    shouldShowDeficitAckShortcut({
      isLive: true,
      reconCashStatus: 'mismatch',
      reconCashDiff: -1200,
    }),
    true
  )
  assert.equal(
    shouldShowDeficitAckShortcut({
      isLive: true,
      reconCashStatus: 'mismatch',
      reconCashDiff: 1200,
    }),
    false
  )
  assert.equal(
    shouldShowDeficitAckShortcut({
      isLive: true,
      cashBlockReason: '防違約安全閘門：券商實盤美元低於本機帳本',
    }),
    true
  )
})
