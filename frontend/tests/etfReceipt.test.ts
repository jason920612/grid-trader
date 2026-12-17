import assert from 'node:assert/strict'
import { test } from 'node:test'
import { etfReceipt } from '../src/utils/etfReceipt.ts'

const partial = { symbol: 'TEST', status: 'partially_filled', quantity: 1200, filled_shares: 1050, working_shares: 150 }
const basket = {
  planned_count: 1, legs: [partial], submitted_count: 0, filled_count: 0, unknown_count: 0,
  rejected_count: 0, skipped_count: 0, cancelled_count: 0, unknown: false, aborted_reason: '', message: '',
}

test('R19 M11 a partially filled basket stays open in both the banner and leg breakdown', () => {
  const result = etfReceipt({
    ...basket, working_count: 1, filled_shares: 1050, working_shares: 150,
    message: '成交 0｜送出 0｜partially_filled',
  }, 'paper_tw')
  assert.equal(result.workingCount, 1)
  assert.ok(result.pending && !result.warning)
  assert.match(result.summary, /掛單中 1 筆/)
  assert.equal(result.quantities, '已成交 1,050 股，掛單中 150 股')
  assert.equal(result.rows[0].text, result.quantities)
  assert.match(result.guidance, /自動核對.*請至歷史委託.*勿重複下單/)
  assert.doesNotMatch(result.summary + result.guidance, /送出 0|全數成交|partially_filled/)
})

test('R19 M11 legacy counts include live partials without duplicating submitted or pending cancels', () => {
  const result = etfReceipt({
    ...basket, planned_count: 6, submitted_count: 2, partial_cancelled_count: 1, filled_count: 1,
    legs: [
      { status: 'submitted', quantity: 10, order: { filled_quantity: 0 } },
      { status: 'partially_filled', quantity: 9, order: { quantity: 9, filled_quantity: 4 } },
      { status: 'cancel_pending', quantity: 8, order: { filled_quantity: 2 } },
      { status: 'partially_filled_cancelled', quantity: 8, order: { filled_quantity: 3 } },
      { status: 'filled', quantity: 7 },
      { status: 'partially_filled', quantity: 2, filled_shares: 2, working_shares: 0 },
    ],
  }, 'paper')
  assert.equal(result.workingCount, 3)
  assert.match(result.summary, /掛單中 3 筆.*全數成交 1 筆.*部分成交後撤銷 1 筆/)
  assert.equal(result.quantities, '已成交 18 股，掛單中 21 股')
  assert.equal(result.rows[1].text, '已成交 4 股，掛單中 5 股')
  assert.match(result.rows[2].text, /掛單中 6 股.*撤單確認中/)
  assert.match(result.rows[3].text, /已成交 3 股.*剩餘已撤銷/)
  assert.equal(result.rows[4].text, '已成交 7 股')
  assert.equal(result.rows[5].active, false)
})

test('R19 M11 explicit zero totals prevail and a terminal partial never becomes a working order', () => {
  const result = etfReceipt({
    ...basket, submitted_count: 1, working_count: 0, working_shares: 0, filled_shares: 0,
    legs: [{ status: 'cancelled', quantity: 10, filled_shares: 0, working_shares: 0 }], cancelled_count: 1,
  }, 'paper')
  assert.equal(result.workingCount, 0)
  assert.equal(result.quantities, '已成交 0 股，掛單中 0 股')
  assert.ok(result.warning && !result.pending)
  assert.doesNotMatch(result.summary, /掛單中|已送出/)
  const legacy = etfReceipt({
    ...basket, legs: [{ status: 'partially_filled_cancelled', quantity: 20, filled_shares: 3 }],
  }, 'paper')
  assert.equal(legacy.workingCount, 0)
  assert.equal(legacy.quantities, '已成交 3 股，掛單中 0 股')
})

test('R19 M11 a replay may have scheduled, active and unresolved legs in one basket with one shared budget', () => {
  const result = etfReceipt({
    ...basket, idempotent_replay: true, queued: true, queued_count: 1, scheduled_open_tw: '2026-12-21 08:30',
    compensations: [{ basket_budget_usd: 12000 }, { basket_budget_usd: 12000 }],
    planned_count: 3, unknown_count: 1, aborted_reason: 'unknown_order',
    legs: [partial, { status: 'queued', quantity: 300 }, { status: 'needs_review', quantity: 100 }],
  }, 'paper_tw')
  assert.equal(result.workingCount, 1)
  assert.equal(result.budget, 12000)
  assert.ok(result.replay && result.warning && result.pending && result.unknown)
  assert.match(result.summary, /掛單中 1 筆.*已預約 1 筆.*待確認 1 筆/)
  assert.match(result.guidance, /2026-12-21 08:30.*自動送出.*自動核對.*解除警示.*勿重複下單/)
  assert.equal(result.rows[1].text, '已預約開盤')
  assert.equal(result.rows[2].text, '待核對')
  assert.doesNotMatch(result.guidance + result.summary, /unknown_order|needs_review|送出 0/)
})

test('R19 M11 an incomplete legacy partial warns about missing counts, and skipped legs do not inflate them', () => {
  const result = etfReceipt({
    ...basket, planned_count: 2, skipped_count: 1, aborted_reason: 'resume_pending',
    legs: [{ status: 'partially_filled', quantity: 100 }, { status: 'skipped_insufficient_cash', quantity: 50 }],
    message: '部分成分股尚未送出，確認安全後自動續送。',
  }, 'paper')
  assert.equal(result.workingCount, 1)
  assert.equal(result.budget, undefined)
  assert.match(result.quantities, /股數待核對/)
  assert.match(result.rows[0].text, /部分成交.*掛單股數待核對/)
  assert.doesNotMatch(result.quantities, /0 股|NaN/)
  assert.equal(result.rows[1].text, '尚未送出')
  assert.match(result.guidance, /自動核對.*續送.*勿重複下單/)
})

test('R19 M11 legacy submitted legs with zero remaining shares are inactive, including pending cancels', () => {
  const result = etfReceipt({
    ...basket, planned_count: 3, submitted_count: 2,
    legs: [
      { status: 'submitted', quantity: 10, filled_shares: 10, working_shares: 0 },
      { status: 'cancel_pending', quantity: 20, filled_shares: 20, working_shares: 0 },
      { status: 'partially_filled', quantity: 50, working_shares: 15 },
    ],
  }, 'paper')
  assert.equal(result.workingCount, 1)
  assert.equal(result.quantities, '已成交 65 股，掛單中 15 股')
  assert.equal(result.rows[2].text, '已成交 35 股，掛單中 15 股')
})
