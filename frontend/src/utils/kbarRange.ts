import type { KBarHistoryMeta, KBarRangeKey } from '../types.ts'

export interface KBarRangeOption {
  key: KBarRangeKey
  label: string
}

/** Shared long-range chart windows for stock K-lines AND custom ETF synthetic K-lines. */
export const KBAR_RANGE_OPTIONS: readonly KBarRangeOption[] = [
  { key: '3m', label: '3M' },
  { key: '6m', label: '6M' },
  { key: '1y', label: '1Y' },
  { key: '3y', label: '3Y' },
  { key: '5y', label: '5Y' },
  { key: 'max', label: '全部' },
] as const

export const DEFAULT_KBAR_RANGE: KBarRangeKey = '6m'

const SOURCE_LABELS: Record<string, string> = {
  yahoo: '免費歷史日K',
  finmind: '免費歷史日K（FinMind 備援）',
  stooq: '免費歷史日K（Stooq 備援）',
  simulated: '模擬日K',
  broker: '券商日K',
}

const LIVE_LABELS: Record<string, string> = {
  shioaji_tw: '永豐即時訂閱縫合',
  shioaji_us: '永豐即時訂閱縫合',
  twse_mis: '證交所即時縫合',
  yahoo: '免費即時縫合',
  simulated_tick: '模擬價縫合',
}

/** Compact chart badge, e.g. `免費歷史日K · 永豐即時訂閱縫合`. */
export function kbarSourceBadge(
  dataSource: string | undefined,
  history?: Pick<KBarHistoryMeta, 'history_source' | 'live_source' | 'live_stitched'> | null
): string {
  const histKey = (history?.history_source || dataSource || '').toLowerCase()
  const base = SOURCE_LABELS[histKey] ?? SOURCE_LABELS[(dataSource || '').toLowerCase()] ?? '歷史日K'
  if (history?.live_stitched && history.live_source) {
    const live = LIVE_LABELS[history.live_source]
    if (live) return `${base} · ${live}`
  }
  return base
}

/** `2021-12-06` -> `2021/12/06 起` (empty when unknown). */
export function kbarStartLabel(startDate: string | null | undefined): string {
  if (!startDate || !/^\d{4}-\d{2}-\d{2}$/.test(startDate)) return ''
  return `${startDate.replaceAll('-', '/')} 起`
}

const WARMUP_RANGE: Record<KBarRangeKey, KBarRangeKey> = {
  '1m': '6m',
  '3m': '1y',
  '6m': '1y',
  '1y': '3y',
  '3y': '5y',
  '5y': '10y',
  '10y': 'max',
  max: 'max',
}

/** Wider range fetched for client-side charts so MA60 is warmed up at the first displayed bar. */
export function warmupRange(range: KBarRangeKey): KBarRangeKey {
  return WARMUP_RANGE[range]
}

/** Inclusive calendar start date (`YYYY-MM-DD`) of a range relative to `today`; `null` for `max`. */
export function rangeStartDate(range: KBarRangeKey, today: Date = new Date()): string | null {
  if (range === 'max') return null
  const d = new Date(today.getFullYear(), today.getMonth(), today.getDate())
  const months: Partial<Record<KBarRangeKey, number>> = { '1m': 1, '3m': 3, '6m': 6 }
  const years: Partial<Record<KBarRangeKey, number>> = { '1y': 1, '3y': 3, '5y': 5, '10y': 10 }
  if (months[range] !== undefined) {
    d.setDate(Math.min(d.getDate(), 28))
    d.setMonth(d.getMonth() - (months[range] as number))
  } else if (years[range] !== undefined) {
    d.setFullYear(d.getFullYear() - (years[range] as number))
  }
  const mm = String(d.getMonth() + 1).padStart(2, '0')
  const dd = String(d.getDate()).padStart(2, '0')
  return `${d.getFullYear()}-${mm}-${dd}`
}

/** Long series render faster & read cleaner with fewer volume bars & no per-bar animations. */
export function isLongRange(range: KBarRangeKey | null | undefined, barCount: number): boolean {
  return range === '3y' || range === '5y' || range === '10y' || range === 'max' || barCount > 500
}
