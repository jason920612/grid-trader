// Run from frontend/: node --test tests/compStatus.test.ts
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { compStatusLabel, intentDaysLabel, waitCodeLabel } from '../src/utils/compStatus.ts'

test('wait codes map to the Wave 2 continuation states', () => {
  assert.match(waitCodeLabel('gap_wait'), /等待回落補進/)
  assert.match(waitCodeLabel('disposition_buy_hold'), /處置股暫停買進/)
  assert.match(waitCodeLabel('t1_locked'), /T\+1 隔日 08:30 出場/)
  assert.match(waitCodeLabel('band_wait'), /跨日排隊/)
  assert.match(waitCodeLabel('cash_wait'), /順延/)
  assert.equal(waitCodeLabel(''), '')
  assert.equal(waitCodeLabel('nonexistent'), '')
})

test('manual intents show their 30-trading-day window; bot legs have none', () => {
  assert.equal(intentDaysLabel({ intent_days_used: 0, intent_max_days: 30 }), '第 1/30 個交易日')
  assert.equal(intentDaysLabel({ intent_days_used: 29, intent_max_days: 30 }), '第 30/30 個交易日')
  assert.equal(intentDaysLabel({ intent_days_used: 3, intent_max_days: 0 }), '')
})

test('gap-cancel statuses are legacy only and never described as an active rule', () => {
  assert.match(compStatusLabel('cancelled_gap_chase', ''), /舊版/)
  assert.match(compStatusLabel('resting_limit', ''), /已轉真實限價單/)
  assert.match(compStatusLabel('executed', ''), /每日續掛/)
})
