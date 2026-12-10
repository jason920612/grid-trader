// Run from frontend/: node --test tests/redteamFixes.test.ts
// Phase 19 red-team P2-18 / P2-21: corporate-action badge + resume confirmation, backend-driven queue hints.
import assert from 'node:assert/strict'
import { test } from 'node:test'
import { corporateActionBadge, getCorporateActionResumeConfirm } from '../src/utils/botControls.ts'
import { queueHintText, waitCodeLabel } from '../src/utils/compStatus.ts'

const base = { symbol: '2330', is_paused: false, status: 'holding' as const, buy_paused: false, pause_reason: null, buy_pause_reason: null }

test('corporate-action pause shows a badge and requires confirmation to resume', () => {
  const paused = { ...base, is_paused: true, status: 'paused' as const, pause_reason: 'corporate_action', corporate_action_note: '2317 係數 0.5000' }
  assert.deepEqual(corporateActionBadge(paused), { label: '除權息暫停待確認', tone: 'danger' })
  const c = getCorporateActionResumeConfirm(paused, 'resume')
  assert.ok(c && /2317 係數 0\.5000/.test(c.message) && c.tone === 'danger')
  assert.equal(getCorporateActionResumeConfirm(paused, 'buys'), null)
})

test('unannounced reference change = buy-only stop badge (exits keep running)', () => {
  const buyStop = { ...base, buy_paused: true, buy_pause_reason: 'corporate_action' }
  assert.equal(corporateActionBadge(buyStop)?.label, '除權息停買待確認')
  assert.ok(getCorporateActionResumeConfirm(buyStop, 'buys'))
  assert.equal(corporateActionBadge({ ...base, buy_paused: true }), null) // user's own sell-only toggle: no badge
  assert.equal(corporateActionBadge({ ...base, is_paused: true, status: 'paused' as const, pause_reason: 'user' }), null)
})

test('queue hints prefer the backend resolution note / wait code, never a hardcoded 09:02', () => {
  assert.equal(queueHintText({ resolution_note: '券商暫時拒單，60 秒後重試', wait_code: 'band_wait' }), '券商暫時拒單，60 秒後重試')
  assert.match(queueHintText({ wait_code: 'preopen_wait', scheduled_open_tw: '今日 08:30' }), /09:00 首筆真實成交.*今日 08:30/)
  assert.equal(queueHintText({ scheduled_open_tw: '' }, '明日 08:30'), '排隊待 明日 08:30 自動送出')
  assert.equal(queueHintText(undefined), '已排入開盤補償佇列')
  assert.doesNotMatch(queueHintText({ scheduled_open_tw: '12/08 08:30' }), /09:02/)
  assert.match(waitCodeLabel('preopen_wait'), /09:00/)
})
