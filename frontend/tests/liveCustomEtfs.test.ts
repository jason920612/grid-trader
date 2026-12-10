// Run from frontend/: node --test tests/liveCustomEtfs.test.ts
import assert from 'node:assert/strict'
import { beforeEach, test } from 'node:test'
import {
  beginCustomEtfDelete,
  endCustomEtfDelete,
  isCustomEtfListFresh,
  isCustomEtfRequestable,
  publishLiveCustomEtfs,
  resetLiveCustomEtfs,
  withoutDeletedCustomEtfs,
} from '../src/utils/liveCustomEtfs.ts'

const A = { id: 'etf-a' }
const B = { id: 'etf-b' }

beforeEach(() => resetLiveCustomEtfs())

test('only ids in the newest dashboard of the account on screen are requestable', () => {
  assert.equal(isCustomEtfRequestable('paper', 'etf-a'), false)
  publishLiveCustomEtfs('paper', [A])
  assert.equal(isCustomEtfRequestable('paper', 'etf-a'), true)
  assert.equal(isCustomEtfRequestable('paper', 'etf-b'), false)
  publishLiveCustomEtfs('paper_tw', [B])
  assert.equal(isCustomEtfRequestable('paper', 'etf-a'), false)
  assert.equal(isCustomEtfRequestable('paper_tw', 'etf-b'), true)
})

test('requests stop while DELETE is in flight and resume if it fails', () => {
  publishLiveCustomEtfs('paper', [A])
  beginCustomEtfDelete('paper', 'etf-a')
  publishLiveCustomEtfs('paper', [A])
  assert.equal(isCustomEtfRequestable('paper', 'etf-a'), false)
  endCustomEtfDelete('paper', 'etf-a', false)
  assert.equal(isCustomEtfRequestable('paper', 'etf-a'), true)
})

test('a dashboard requested before the DELETE cannot resurrect the ETF', () => {
  publishLiveCustomEtfs('paper', [A, B])
  beginCustomEtfDelete('paper', 'etf-a')
  endCustomEtfDelete('paper', 'etf-a', true)
  assert.deepEqual(withoutDeletedCustomEtfs('paper', [A, B], (e) => e.id), [B])
  assert.deepEqual(withoutDeletedCustomEtfs('paper_tw', [A], (e) => e.id), [A])
  publishLiveCustomEtfs('paper', [A, B])
  assert.equal(isCustomEtfRequestable('paper', 'etf-a'), false)
  assert.equal(isCustomEtfRequestable('paper', 'etf-b'), true)
})

test('an ETF list older than the poll interval is not trusted by background timers', () => {
  assert.equal(isCustomEtfListFresh(0), false)
  publishLiveCustomEtfs('paper', [A], 1_000)
  assert.equal(isCustomEtfListFresh(31_000), true)
  assert.equal(isCustomEtfListFresh(301_000), false)
})
