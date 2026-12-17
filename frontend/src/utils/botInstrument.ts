import type {
  BotItem,
  CashflowEntry,
  ETFBasketLeg,
  OrderRecord,
  QueuedCompensationOrder,
  TakeProfitTierState,
  TrancheState,
} from '../types'

/** What the terminal is showing. `customEtfId` wins: an ETF ticker and a stock symbol are never the same instrument. */
export interface Instrument {
  symbol: string
  customEtfId: string | null
}

type BotRef = Pick<BotItem, 'id' | 'symbol' | 'custom_etf_id'>

export function isBotOfInstrument(bot: BotRef, ins: Instrument): boolean {
  return ins.customEtfId
    ? bot.custom_etf_id === ins.customEtfId
    : !bot.custom_etf_id && bot.symbol === ins.symbol
}

/** Bot whose grid is drawn on the chart/ladder: the first one that is not paused, else the first one. */
export function pickChartBot<T extends BotRef & Pick<BotItem, 'status'>>(
  bots: readonly T[],
  ins: Instrument
): T | null {
  const own = bots.filter((b) => isBotOfInstrument(b, ins))
  return own.find((b) => b.status !== 'paused') || own[0] || null
}

/** Real tickers only: an ETF bot's `symbol` must never make the search box treat the ETF ticker as a stock. */
export function stockSymbolsOfBots(bots: readonly BotRef[]): string[] {
  return bots.filter((b) => !b.custom_etf_id && b.symbol).map((b) => b.symbol.toUpperCase())
}

function belongsToEtf(botId: string | null, etfId: string, bots: readonly BotRef[]): boolean {
  return botId === etfId || bots.some((b) => b.id === botId && b.custom_etf_id === etfId)
}

/** ETF: its basket orders plus its bots' child orders (whose symbols are constituents). Stock: by symbol. */
export function isOrderOfInstrument(
  order: Pick<OrderRecord, 'bot_id' | 'symbol' | 'custom_etf_id'>,
  ins: Instrument,
  bots: readonly BotRef[]
): boolean {
  return ins.customEtfId
    ? order.custom_etf_id === ins.customEtfId || belongsToEtf(order.bot_id, ins.customEtfId, bots)
    : order.symbol === ins.symbol
}

export function isQueueRowOfInstrument(
  row: Pick<QueuedCompensationOrder, 'bot_id' | 'symbol' | 'custom_etf_id'>,
  ins: Instrument,
  bots: readonly BotRef[]
): boolean {
  return ins.customEtfId
    ? row.custom_etf_id === ins.customEtfId || belongsToEtf(row.bot_id, ins.customEtfId, bots)
    : row.symbol === ins.symbol
}

/** `ins.symbol` is the ETF ticker here, so cash-flow rows of already deleted ETF bots still match. */
export function isLedgerRowOfInstrument(
  row: Pick<CashflowEntry, 'bot_id' | 'symbol'>,
  ins: Instrument,
  bots: readonly BotRef[]
): boolean {
  return (
    row.symbol === ins.symbol ||
    Boolean(ins.customEtfId && belongsToEtf(row.bot_id, ins.customEtfId, bots))
  )
}

/** Child order of an ETF bot (also after that bot was deleted), as opposed to a manual ETF basket order. */
export function isEtfBotOrder(
  order: Pick<OrderRecord, 'bot_id' | 'leg_type' | 'etf_basket_id'>,
  bots: readonly BotRef[]
): boolean {
  return (
    order.leg_type !== 'custom_etf' &&
    (Boolean(order.etf_basket_id) || bots.some((b) => b.id === order.bot_id && b.custom_etf_id))
  )
}

export function trancheStatusLabel(
  tr: Pick<TrancheState, 'status' | 'etf_basket_id' | 'filled_shares'>, isPaper: boolean
) {
  switch (tr.status) {
    case 'filled': return '已成交'
    case 'staged': return '逼近預掛中'
    case 'submitted': return isPaper ? '模擬委託中' : '券商委託中'
    case 'cancel_pending': return '撤單確認中'
    case 'unknown': return '狀態不明（待查）'
    case 'skipped':
      return tr.etf_basket_id && (tr.filled_shares ?? 0) === 0 ? '已取消（不自動補買）' : '已略過'
  }
}

/** Money still needed for a batch. ETF batches are priced per constituent, never total shares x NAV. */
export function estimateTrancheRemainingCost(
  tranche: Pick<TrancheState, 'allocated_usd' | 'planned_shares' | 'filled_shares' | 'etf_legs'>,
  price: number,
  isEtf: boolean
): number {
  const missing = Math.max(tranche.planned_shares - tranche.filled_shares, 0)
  if (!isEtf) return missing * price
  const legs = tranche.etf_legs || []
  if (legs.length > 0 && legs.every((l) => l.est_price > 0)) {
    return legs.reduce((sum, l) => sum + Math.max(l.planned_shares - l.filled_shares, 0) * l.est_price, 0)
  }
  return tranche.planned_shares > 0 ? (tranche.allocated_usd * missing) / tranche.planned_shares : 0
}

/** Approximate proceeds of an ETF take-profit tier at its target NAV, or null when nothing is held yet. */
export function estimateEtfTierValue(
  tier: Pick<TakeProfitTierState, 'tier' | 'status' | 'sell_ratio_pct' | 'target_price' | 'etf_legs'>,
  tiers: readonly Pick<TakeProfitTierState, 'status' | 'sell_ratio_pct'>[],
  costBasis: number,
  avgCostNav: number
): number | null {
  if (tier.status === 'filled') {
    const sold = (tier.etf_legs || []).reduce((sum, l) => sum + l.filled_value_usd, 0)
    return sold > 0 ? sold : null
  }
  const openRatio = tiers.reduce((sum, t) => sum + (t.status === 'filled' ? 0 : t.sell_ratio_pct), 0)
  if (!tier.target_price || costBasis <= 0 || avgCostNav <= 0 || openRatio <= 0) return null
  return (costBasis / avgCostNav) * tier.target_price * (tier.sell_ratio_pct / openRatio)
}

export function sumLegCost(legs: readonly ETFBasketLeg[] | undefined): number {
  return (legs || []).reduce((sum, l) => sum + l.est_cost_usd, 0)
}

/** 缺口補單 (第 N 次): N is the attempt that is waiting, or the last one made once the row is closed. */
export function gapFillLabel(
  row: Pick<QueuedCompensationOrder, 'is_gap_fill' | 'retry_count' | 'status'>
): string | null {
  if (!row.is_gap_fill) return null
  const done = row.retry_count ?? 0
  return `缺口補單 (第 ${row.status === 'queued' ? done + 1 : Math.max(done, 1)} 次)`
}
