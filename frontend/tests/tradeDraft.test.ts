import assert from 'node:assert/strict'
import { test } from 'node:test'
import { botDraft, botDraftInput, botPlanSummary, botPreviewForTicket, parseBotDraft, parseSpotDraft } from '../src/utils/tradeDraft.ts'
import { mockStorage } from './mockStorage.ts'

test('P1-09 backspace and retype preserve every keystroke through blur and the live confirmation', () => {
  let draft = botDraft('wide_grid', true)
  let error = ''
  const input = (field: keyof typeof draft) => botDraftInput(draft, field,
    (key, value) => { draft = { ...draft, [key]: value } },
    () => { error = parseBotDraft(draft, true, false).error })
  for (const [field, replacement] of [
    ['budgetUsd', '50000'], ['tp1', '8'], ['tp2', '22.5'], ['trailingStop', '4'],
    ['w1', '25'], ['w2', '31'], ['w3', '44'], ['d1', '0'], ['d2', '7.5'], ['d3', '20'],
  ] as const) {
    input(field).onChange({ target: { value: '' } })
    assert.equal(input(field).value, '')
    assert.equal(error, '')
    input(field).onBlur()
    assert.match(error, /請輸入/)
    assert.equal(parseBotDraft(draft, true, false).values, null)
    for (const digit of replacement) {
      const value = input(field).value + digit
      input(field).onChange({ target: { value } })
      assert.equal(input(field).value, value)
    }
    input(field).onBlur()
    assert.equal(error, '')
  }
  const { values } = parseBotDraft(draft, true, false)
  assert.deepEqual(values, {
    budget_usd: 50000, tranche_weights: [25, 31, 44], buy_drops_pct: [0, 7.5, 20],
    tp1_pct: 8, tp2_pct: 22.5, trailing_stop_pct: 4, skim_ratio_pct: 70,
  })
  const message = botPlanSummary(values, false)
  assert.match(message, /分 3 批.*25 \/ 31 \/ 44.*0% \/ 7.5% \/ 20%/)
  assert.match(message, /TP1 \+8%.*TP2 \+22.5%.*\n移動停損 4%.*利潤抽水 70%/)
  assert.match(botPlanSummary(values, true), /不啟用 TP1、TP2 或移動停損.*手動賣出/)
})

test('P1-09 invalid drafts never produce a payload, even without a blur event', () => {
  const base = botDraft('deep_martingale', false)
  for (const [patch, hint] of [
    [{ budgetUsd: '499' }, /投入額度/], [{ budgetUsd: '1e6' }, /投入額度/],
    [{ w2: '-1' }, /第 2 批權重/], [{ w1: '0', w2: '0', w3: '0' }, /不可全部為 0/],
    [{ d1: ' ' }, /第 1 批跌幅/], [{ d3: '95' }, /第 3 批跌幅/],
    [{ tp1: '0' }, /TP1/], [{ tp1: '500' }, /TP1/], [{ tp2: '15' }, /TP2/],
    [{ tp2: '1000' }, /TP2/], [{ trailingStop: '.' }, /移動停損/],
    [{ trailingStop: '95' }, /移動停損/], [{ trailingStop: 'Infinity' }, /移動停損/],
    [{ skimRatio: '101' }, /抽水/], [{ manualRefHigh: '0' }, /參考高點/],
    [{ manualRefHigh: '12abc' }, /參考高點/],
  ] as const) {
    const parsed = parseBotDraft({ ...base, ...patch }, false, true)
    assert.equal(parsed.values, null)
    assert.match(parsed.error, hint)
  }
  assert.equal(parseBotDraft({ ...base, budgetUsd: '999' }, true, false).values, null)
  assert.ok(parseBotDraft({ ...base, budgetUsd: '1000', w1: '0', trailingStop: '94.99' }, true, true).values)
  const high = parseBotDraft({ ...base, manualRefHigh: '124.6', skimRatio: '0' }, false, true)
  assert.equal(high.values?.reference_high, 124.6)
  assert.equal(high.values?.skim_ratio_pct, 0)
  assert.equal(parseBotDraft(base, false, true).values?.reference_high, undefined)
})

test('P1-09 spot shares cannot be silently rounded and optional price fields follow the order type', () => {
  for (const shares of ['', '0', '-1', '2.9', '0x10', '1e3', '9007199254740993']) {
    assert.match(parseSpotDraft(shares, '12', '', false).error, /整數股數/)
  }
  assert.match(parseSpotDraft('1', '', '', false).error, /限價/)
  assert.match(parseSpotDraft('1', '2.5', '-1', false).error, /目標金額/)
  assert.equal(parseSpotDraft('1000', '', '', true).error, '')
  assert.deepEqual(parseSpotDraft('15', '.5', '', false), { quantity: 15, price: 0.5, error: '' })
})

test('D09-P2-3 a pending confirmation cannot outlive its panel, preview, account or server', async t => {
  mockStorage(t)
  const { isCurrentTicket } = await import('../src/utils/useTradeContext.ts')
  const { getServerUrl, setSelectedAccountId } = await import('../src/api.ts')
  setSelectedAccountId('paper')
  t.after(() => setSelectedAccountId(''))
  const ticket = { account: 'paper', signature: 'AAA', server: getServerUrl(), ready: true } as const
  assert.ok(isCurrentTicket(ticket, ticket))
  assert.ok(!isCurrentTicket(ticket, null))
  assert.ok(!isCurrentTicket(ticket, { ...ticket, signature: 'BBB' }))
  assert.ok(!isCurrentTicket(ticket, { ...ticket })) // switched away and back
  const blocked = { ...ticket, ready: false }
  assert.ok(!isCurrentTicket(blocked, blocked))
  const oldServer = { ...ticket, server: 'previous' }
  assert.ok(!isCurrentTicket(oldServer, oldServer))
  setSelectedAccountId('paper_tw')
  assert.ok(!isCurrentTicket(ticket, ticket))
})

test('D09-P2-4 paper and broker bots require a matching successful preview, then recover after a fresh one', () => {
  for (const account of ['paper', 'paper_tw', 'shioaji_live']) {
    const sig = JSON.stringify([account, 'AAA', 5000])
    const preview = { sig, data: { untradable_reason: '', budget_sufficient: true } }
    const empty = { data: null, tradable: false }
    assert.deepEqual(botPreviewForTicket(null, sig, ''), empty)
    assert.deepEqual(botPreviewForTicket(preview, sig.replace('AAA', 'BBB'), ''), empty)
    assert.deepEqual(botPreviewForTicket(preview, sig.replace('5000', '8000'), ''), empty)
    assert.deepEqual(botPreviewForTicket(preview, sig, '試算失敗'), empty)
    assert.ok(!botPreviewForTicket({ sig, data: { budget_sufficient: false } }, sig, '').tradable)
    assert.ok(!botPreviewForTicket({ sig, data: { untradable_reason: '暫停交易' } }, sig, '').tradable)
    assert.deepEqual(botPreviewForTicket(preview, sig, ''), { data: preview.data, tradable: true })
  }
})
