// From frontend/: node --test tests/*.test.ts
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { registerHooks } from 'node:module'
import { test } from 'node:test'
import { createElement } from 'react'
import { renderToStaticMarkup } from 'react-dom/server'
import { orderRowState, visibleOrders } from '../src/utils/orderDisplay.ts'
import { orderErrorNotice, orderNotice } from '../src/utils/orderNotice.ts'
import { applySyncReport, reconcileDashboard, reconcileStatus } from '../src/utils/reconcileStatus.ts'
import { brokerCashForReview, resolveVerifiedBrokerNetCash } from '../src/utils/cashDisplay.ts'

test('R21 D11 PriceLadder renders localized tranche tooltips even for an unfamiliar status', async t => {
  // Node strips TS types but does not transform JSX. Compile only this component in memory.
  const { default: ts } = await import('typescript')
  const component = new URL('../src/components/PriceLadder.tsx', import.meta.url)
  const hooks = registerHooks({
    load(url, context, nextLoad) {
      if (url !== component.href) return nextLoad(url, context)
      const { outputText } = ts.transpileModule(readFileSync(component, 'utf8'), {
        fileName: 'PriceLadder.tsx',
        compilerOptions: { jsx: ts.JsxEmit.ReactJSX, target: ts.ScriptTarget.ES2022, module: ts.ModuleKind.ESNext },
      })
      return { format: 'module', source: outputText, shortCircuit: true }
    },
  })
  t.after(() => hooks.deregister())
  const { PriceLadder } = await import(component.href)
  const labels = {
    pending: '等待觸價', waiting: '等待觸價', staged: '預約準備中', submitted: '掛單中', filled: '已成交',
    cancel_pending: '撤單確認中，系統將自動更新', cancelled: '已撤銷',
    needs_review: '待核對，請至委託紀錄確認', unknown: '委託確認中，系統將自動對帳',
    future_status: '狀態更新中',
  }
  const tranches = Object.keys(labels).map((status, index) => ({ status, index, trigger_price: 10, weight_pct: 10 }))
  const html = renderToStaticMarkup(createElement(PriceLadder, { bot: { tranches, tp_tiers: [] } }))
  const titles = Array.from(html.matchAll(/title="([^"]*)"/g), match => match[1])
  assert.equal(titles.length, tranches.length)
  Object.values(labels).forEach((label, i) => {
    assert.ok(titles[i].includes(label), titles[i])
    assert.doesNotMatch(titles[i], /[a-z_]/i)
  })
})

test('F13 keeps old tentative fills and all working orders ahead of capped history, exactly once', () => {
  const final = { status: 'filled', quantity: 100, filled_quantity: 100 }
  const history = Array.from({ length: 200 }, (_, i) => ({ ...final, id: String(i) }))
  const tentative = { ...final, id: 'provisional', tentative_fill_price: true }
  const working = ['pending_submit', 'unknown', 'needs_review', 'cancel_pending', 'submitted', 'partially_filled']
    .map(status => ({ status, id: status, quantity: 100, filled_quantity: 0 }))
  const partial = { ...working.at(-1), tentative_fill_price: true }
  const rows = visibleOrders([...history, ...working.slice(0, -1), partial, tentative])
  assert.deepEqual(rows.slice(0, 7), [...working.slice(0, -1), partial, tentative])
  assert.deepEqual(rows.slice(7), history.slice(0, 18))
  assert.equal(visibleOrders([...history, ...Array(30).fill(tentative)]).length, 45)
  assert.equal(orderRowState(partial).canResolve, false)
  assert.equal(orderRowState({ ...tentative, status: 'cancelled' }).canResolve, false)
  assert.equal(visibleOrders([...history, { ...tentative, status: 'cancelled' }])[0].id, tentative.id)
})

test('F13 a tentative full fill offers price and fee review without an unfilled closeout', () => {
  const order = { status: 'filled', quantity: 100, filled_quantity: 100, tentative_fill_price: true }
  const row = orderRowState(order)
  assert.equal(row.badge.lbl, '成交價待確認')
  assert.match(row.badge.cls, /amber|sky/)
  assert.match(row.badge.note, /暫估均價入帳.*自動核對.*確認價格與手續費/)
  assert.equal(row.canResolve, true)
  assert.equal(row.full, true)
  assert.equal(orderRowState({ ...order, filled_quantity: undefined }).full, true)
  const confirmed = orderRowState({ ...order, tentative_fill_price: false })
  assert.equal(confirmed.badge.lbl, '已成交')
  assert.equal(confirmed.canResolve, false)
  for (const status of ['unknown', 'needs_review']) {
    const incomplete = orderRowState({ ...order, status, filled_quantity: 20 })
    assert.equal(incomplete.full, false)
    assert.equal(incomplete.canResolve, true)
  }
})

test('F15 translates terms in place and retains the trader’s original explanation', () => {
  assert.equal(orderNotice('帳號 shioaji_live 操作逾時，請先確認委託。'), '帳號 永豐美股實盤 操作逾時，請先確認委託。')
  assert.equal(orderNotice('手續費 fee_usd 格式錯誤，請輸入 0。'), '手續費格式錯誤，請輸入 0。')
  assert.equal(orderNotice('補償單處理中'), '補償單處理中')
  assert.equal(orderNotice('補償單 processing，已保留圈存。'), '補償單 處理中，已保留圈存。')
  assert.equal(orderNotice('shioaji_tw_live 對帳中，shioaji_sim 可操作。'), '永豐台股實盤 對帳中，永豐模擬帳戶 可操作。')
  assert.match(orderNotice('其他欄位 custom_field 有誤，請重新核對。'), /請重新核對/)
})

test('F15 API sentinels have a specific next step, even without Chinese in the response', () => {
  assert.equal(orderNotice(new Error('UNAUTHORIZED_PIN')), '交易密碼驗證已失效，請重新輸入密碼解鎖')
  assert.equal(orderNotice('NO_SERVER_URL'), '尚未設定伺服器連線網址，請先完成連線設定')
  assert.equal(orderNotice('NETWORK_UNREACHABLE'), '無法連線至交易伺服器，請檢查網路或服務狀態後重試')
  assert.equal(orderNotice('Error: NETWORK_UNREACHABLE'), orderNotice('NETWORK_UNREACHABLE'))
})

test('F15 keeps the recovery advice next to developer diagnostics and hides raw order references', () => {
  for (const code of ['NeedsReview', 'CancelPending', 'PendingSubmit', 'PartiallyFilled', 'SessionNotEstablished']) {
    const notice = orderNotice('委託狀態 OrderStatus::' + code + '，仍保留圈存。請至券商核對。')
    assert.ok(!notice.includes(code))
    assert.doesNotMatch(notice, /OrderStatus/)
    assert.match(notice, /仍保留圈存。請至券商核對。/)
    assert.match(orderNotice(code), /確認前請勿重複操作/)
  }
  const notice = orderNotice([
    '請核對成交，帳款未變更。Traceback (most recent call last):',
    '  File "app.py", line 42, in update',
    'SQLITE_BUSY: database locked',
    '委託 00000000-0000-4000-8000-000000000000 稍後自動重查。',
  ].join('\n'))
  assert.doesNotMatch(notice, /Traceback|SQLITE|locked|File|0000/)
  assert.match(notice, /請核對成交，帳款未變更。.*稍後自動重查/s)
  assert.doesNotMatch(notice, /\n{3}/)
  assert.equal(orderNotice('請查 local-order 的成交。', { id: 'local-order', symbol: 'TEST' }), '請查 TEST 的成交。')
  assert.match(orderNotice('SQLITE_ERROR: busy'), /核對.*圈存.*勿重複/)
  assert.match(orderErrorNotice('補償單結算', new Error('NETWORK_UNREACHABLE')), /結算尚未確認.*無法連線.*圈存與餘額待核對.*勿重複操作/)
  assert.match(orderErrorNotice('確認成交', new Error('已依券商明細更新成交價。請重新整理。')), /已依券商明細更新成交價/)
})

test('F16 unverified inventory overrides a positive cash difference, matched status and settlement fallback', () => {
  const surplus = {
    status: 'mismatch', positions_verified: false, mismatches: [],
    cash: { supported: true, status: 'mismatch', diff_usd: -3, adjusted_diff_usd: 12 },
  }
  for (const status of ['mismatch', 'matched', 'unverified']) {
    const result = reconcileStatus({ ...surplus, status, cash: { ...surplus.cash, settlement_fallback: true } }, false)
    assert.equal(result.hasCashSurplusOnly, false)
    assert.equal(result.indicator, 'animate-pulse bg-amber-400')
    assert.match(result.message, /庫存待券商確認.*自動重查/)
    assert.doesNotMatch(result.message, /庫存與防違約正常/)
  }
  const server = reconcileStatus({ ...surplus, message: 'shioaji_live 庫存待券商確認，請稍後重查。' }, false)
  assert.equal(server.message, '永豐美股實盤 庫存待券商確認，請稍後重查。')
  assert.equal(reconcileStatus(surplus, true).isPositionsUnverified, false)
  for (const positions_verified of [true, undefined]) {
    const result = reconcileStatus({ ...surplus, positions_verified }, false)
    assert.equal(result.hasCashSurplusOnly, true)
    assert.equal(result.indicator, 'bg-[#00B578]')
  }
  const deficit = reconcileStatus({ ...surplus, cash: { ...surplus.cash, adjusted_diff_usd: -3 } }, false)
  assert.equal(deficit.showCashDeficitDetails, true)
  assert.equal(deficit.showReconMismatchBanner, true)
  assert.equal(deficit.indicator, 'animate-pulse bg-amber-400')
})

test('M09 failed or incomplete sync invalidates previous green labels and verified cash until a newer report', () => {
  const cash = { supported: true, status: 'matched', effective_broker_cash_usd: 1200 }
  const matched = {
    status: 'matched', positions_verified: true, message: '券商對帳一致。庫存與防違約正常',
    last_sync_at: '2026-12-10T10:00:00+08:00', cash,
  }
  const dashboard = { reconciliation: { ...matched, corrupt_manual_positions_warning: '另有帳本異常' } }
  for (const failure of [
    { status: 'unavailable' }, { status: 'unverified' }, { positions_verified: false },
    { status: 'unavailable', positions_verified: undefined }, { status: 'unverified', positions_verified: undefined },
    { cash: { ...cash, status: 'unavailable' } }, { cash: { ...cash, status: 'unverified' } },
  ]) {
    const failed = applySyncReport(dashboard, { ...matched, ...failure })
    for (const view of [failed, reconcileDashboard(failed, dashboard)]) {
      assert.equal(view.reconciliation.corrupt_manual_positions_warning, '另有帳本異常')
      const status = reconcileStatus(view.reconciliation, false)
      assert.ok(status.showPendingBanner)
      assert.match(status.indicator, /amber/)
      assert.doesNotMatch(status.message, /一致|正常/)
      assert.match(status.message, /請/)
      assert.equal(resolveVerifiedBrokerNetCash(view.reconciliation.cash, view.reconciliation), null)
      assert.equal(brokerCashForReview(view.reconciliation), null)
    }
    const recovered = reconcileDashboard(failed, {
      reconciliation: { ...matched, last_sync_at: '2026-12-10T10:00:01+08:00' },
    })
    assert.equal(reconcileStatus(recovered.reconciliation, false).indicator, 'bg-[#00B578]')
    assert.equal(resolveVerifiedBrokerNetCash(cash, recovered.reconciliation), 1200)
  }
  const noResponse = applySyncReport(dashboard, null)
  assert.equal(noResponse.reconciliation.cash, undefined)
  assert.equal(reconcileDashboard(noResponse, dashboard).reconciliation.status, 'unavailable')
  const anotherAccount = { ...dashboard, account: { account_id: 'paper_tw' } }
  assert.equal(reconcileDashboard(noResponse, anotherAccount), anotherAccount)
  assert.equal(resolveVerifiedBrokerNetCash({ ...cash, status: 'unavailable' }), null)
})
