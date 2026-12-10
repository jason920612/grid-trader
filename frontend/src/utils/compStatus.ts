// Wave 2 (A1/A3/A4/A9/A11): human labels for why a persistent intent is still waiting.
import type { MarketType, QueuedCompensationOrder } from '../types'

export const WAIT_CODE_LABELS: Record<string, string> = {
  gap_wait: '等待回落補進（跳空不取消，掛在上限／底價續等）',
  cash_wait: '資金暫不足 · 自動順延',
  band_wait: '超出漲跌停 · 跨日排隊',
  t1_locked: '次一交易日 08:30 出場',
  disposition_buy_hold: '處置股暫停買進 · 解除後自動恢復',
  disposition_reserve_failed: '處置股預收券重試中',
  market_closed: '盤外排隊 · 開盤自動送出',
  preopen_wait: '預約市價單 · 等 09:00 首筆真實成交後以當時最佳價送出',
  unknown_reconcile: 'API 自動對帳中 · 確認結果後自動解除',
  basket_reconcile: '同籃子委託對帳中 · 確認後自動續送',
}

/**
 * Red-team P2-21: the queue hint shows WHY the intent waits, straight from the backend (resolution_note first,
 * then the machine wait code), and only otherwise the scheduled time — never a hardcoded "09:02".
 */
export function queueHintText(
  c: {
    resolution_note?: string | null
    wait_code?: string | null
    scheduled_open_tw?: string | null
    cap_mode?: string | null
  } | null | undefined,
  fallbackScheduled = '',
  market: MarketType = 'US'
): string {
  const note = (c?.resolution_note ?? '').trim()
  if (note) return note
  const isBestOpen = c?.cap_mode === 'best_open'
  const wait = waitCodeLabel(c?.wait_code, market, c?.cap_mode)
  const when = (c?.scheduled_open_tw ?? '').trim() || fallbackScheduled.trim()
  if (wait) return when ? `${wait}（${when}）` : wait
  if (isBestOpen) {
    if (market === 'TW') {
      return when
        ? `排隊待 ${when}，09:00 首筆真實成交後以當時最佳價送出`
        : '預約市價單 · 等 09:00 首筆真實成交後以當時最佳價送出'
    }
    return when ? `排隊待 ${when}，開盤後自動以當時最佳價送出` : '預約市價單 · 開盤後自動以當時最佳價送出'
  }
  if (market === 'TW') return when ? `排隊待 ${when} 起掛出 ROD` : '已排入預約佇列（08:30 起掛出 ROD）'
  return when ? `排隊待 ${when} 自動送出` : '已排入開盤補償佇列'
}

export function waitCodeLabel(
  code: string | null | undefined,
  market: MarketType = 'US',
  capMode?: string | null
): string {
  if (!code) return ''
  // TW off-hours best_open MKT waits for 09:00 first real print; LMT intents go out at 08:30 (pre-open auction)
  if (code === 'market_closed') {
    if (capMode === 'best_open') {
      return market === 'TW'
        ? '預約市價單 · 等 09:00 首筆真實成交後以當時最佳價送出'
        : '預約市價單 · 美股開盤後自動以當時最佳價送出'
    }
    return market === 'TW' ? '盤外排隊 · 08:30 起自動掛出 ROD' : '盤外排隊 · 美股開盤後自動送出'
  }
  return WAIT_CODE_LABELS[code] ?? ''
}

/** "第 3/30 個交易日" for manual intents (max-days > 0), '' for bot legs (no limit). */
export function intentDaysLabel(c: Pick<QueuedCompensationOrder, 'intent_days_used' | 'intent_max_days'>): string {
  const max = c.intent_max_days ?? 0
  if (!max) return ''
  const used = Math.max(c.intent_days_used ?? 0, 0)
  return `第 ${Math.min(used + 1, max)}/${max} 個交易日`
}

/** Legacy statuses that can no longer be produced (kept only so old rows still render honestly). */
export function compStatusLabel(
  status: QueuedCompensationOrder['status'],
  scheduled: string,
  opts: { isPaper?: boolean } = {}
): string {
  const real = opts.isPaper ? '模擬' : '真實'
  switch (status) {
    case 'queued':
      return `排隊待 ${scheduled}`
    case 'processing':
      return '送單中'
    case 'resting_limit':
      return `舊版鎖價單（已轉${real}限價單）`
    case 'executed':
      return `已送出${real}委託（未成交每日續掛）`
    case 'converted_to_signal':
      return '歷史舊版訊號'
    case 'cancelled_gap_chase':
    case 'cancelled_gap_drop':
      return '舊版跳空撤單（新版已停用）'
    case 'expired_unfilled':
      return '已達有效期／失效'
    case 'cancelled_user':
      return '使用者已取消'
    case 'failed':
      return '執行失敗'
    default:
      return status
  }
}
