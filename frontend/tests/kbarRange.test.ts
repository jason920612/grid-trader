// Run from frontend/: node --test tests/kbarRange.test.ts
import assert from 'node:assert/strict'
import { test } from 'node:test'
import {
  DEFAULT_KBAR_RANGE,
  KBAR_RANGE_OPTIONS,
  isLongRange,
  kbarSourceBadge,
  kbarStartLabel,
  rangeStartDate,
  warmupRange,
} from '../src/utils/kbarRange.ts'

test('long-range options cover 3M..5Y + 全部 for stocks and custom ETFs', () => {
  assert.deepEqual(
    KBAR_RANGE_OPTIONS.map((o) => o.key),
    ['3m', '6m', '1y', '3y', '5y', 'max']
  )
  assert.equal(KBAR_RANGE_OPTIONS.at(-1)?.label, '全部')
  assert.ok(KBAR_RANGE_OPTIONS.some((o) => o.key === DEFAULT_KBAR_RANGE))
})

test('source badge shows free history + authoritative live stitch source', () => {
  assert.equal(
    kbarSourceBadge('yahoo', { history_source: 'yahoo', live_source: 'shioaji_tw', live_stitched: true }),
    '免費歷史日K · 永豐即時訂閱縫合'
  )
  assert.equal(
    kbarSourceBadge('yahoo', { history_source: 'finmind', live_source: 'twse_mis', live_stitched: true }),
    '免費歷史日K（FinMind 備援） · 證交所即時縫合'
  )
  // Not stitched (stale / closed market) -> no live claim
  assert.equal(
    kbarSourceBadge('yahoo', { history_source: 'yahoo', live_source: 'shioaji_us', live_stitched: false }),
    '免費歷史日K'
  )
  assert.equal(kbarSourceBadge('simulated', null), '模擬日K')
  assert.equal(kbarSourceBadge(undefined, undefined), '歷史日K')
})

test('calendar range start dates and MA warm-up ranges', () => {
  const today = new Date(2026, 11, 5) // 2026-12-05 local
  assert.equal(rangeStartDate('max', today), null)
  assert.equal(rangeStartDate('3m', today), '2026-09-05')
  assert.equal(rangeStartDate('6m', today), '2026-06-05')
  assert.equal(rangeStartDate('1y', today), '2025-12-05')
  assert.equal(rangeStartDate('5y', today), '2021-12-05')
  assert.equal(rangeStartDate('1m', new Date(2026, 2, 31)), '2026-02-28')
  // warm-up always covers at least the requested window
  for (const o of KBAR_RANGE_OPTIONS) {
    const w = warmupRange(o.key)
    const ws = rangeStartDate(w, today)
    const s = rangeStartDate(o.key, today)
    assert.ok(ws === null || (s !== null && ws < s), `${o.key} -> ${w}`)
  }
})

test('start label and long-range detection', () => {
  assert.equal(kbarStartLabel('2021-12-06'), '2021/12/06 起')
  assert.equal(kbarStartLabel(null), '')
  assert.equal(kbarStartLabel('bad'), '')
  assert.equal(isLongRange('max', 10), true)
  assert.equal(isLongRange('5y', 10), true)
  assert.equal(isLongRange('1y', 250), false)
  assert.equal(isLongRange(null, 1200), true)
})
