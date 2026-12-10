import type {
  BotItem,
  BrokerType,
  DashboardSnapshot,
  GlobalLiveSummary,
  ManualPositionItem,
  MarketType,
  Quote,
  WatchlistItem,
} from '../types'
import { isTwAccount } from './format'

export type QuoteStreamTier = 'live' | 'sim'

export interface LiveQuoteBatch {
  market: MarketType
  tier: QuoteStreamTier
  quotes: Quote[]
}

export interface TimedLiveQuote {
  quote: Quote
  receivedAtMs: number
}

/** Max age (ms) for an unbacked WS quote entry to be used before REST quote lands on symbol switch. */
export const LIVE_QUOTE_UNBACKED_MAX_AGE_MS = 60_000

/**
 * Audit P2-3 / P2-4: Strict live/sim/paper/ibkr isolation on the wire.
 * Only Shioaji accounts consume Shioaji stream pushes, and strictly from their own tier.
 */
export function expectedQuoteStreamForAccount(
  accountId: BrokerType | ''
): { market: MarketType; tier: QuoteStreamTier } | null {
  switch (accountId) {
    case 'shioaji_live':
      return { market: 'US', tier: 'live' }
    case 'shioaji_sim':
      return { market: 'US', tier: 'sim' }
    case 'shioaji_tw_live':
      return { market: 'TW', tier: 'live' }
    case 'shioaji_tw_sim':
      return { market: 'TW', tier: 'sim' }
    default:
      return null
  }
}

const LIVE_STREAM_SOURCES = new Set(['shioaji_us', 'shioaji_tw'])

function round2(n: number): number {
  return Math.round(n * 100) / 100
}

function finiteNumber(v: unknown): number | null {
  return typeof v === 'number' && Number.isFinite(v) ? v : null
}

function parseQuoteRow(raw: unknown): Quote | null {
  if (!raw || typeof raw !== 'object') return null
  const o = raw as Record<string, unknown>
  const symbol = typeof o.symbol === 'string' ? o.symbol.trim().toUpperCase() : ''
  const price = finiteNumber(o.price)
  const source = typeof o.source === 'string' ? o.source : ''
  if (!symbol || price === null || price <= 0) return null
  if (!LIVE_STREAM_SOURCES.has(source)) return null
  if (o.is_override === true) return null

  const prevClose = finiteNumber(o.prev_close) ?? price
  const changePct = finiteNumber(o.change_pct) ?? 0
  const high52w = finiteNumber(o.high_52w) ?? price
  const low52w = finiteNumber(o.low_52w) ?? price
  const drawdownPct = finiteNumber(o.drawdown_pct) ?? 0
  const extPrice = finiteNumber(o.extended_price)
  const extChg = finiteNumber(o.extended_change_pct)
  const extSess = o.extended_session === 'pre' || o.extended_session === 'post' ? o.extended_session : null

  return {
    symbol,
    price,
    prev_close: prevClose,
    change_pct: changePct,
    high_52w: high52w,
    low_52w: low52w,
    drawdown_pct: drawdownPct,
    timestamp: typeof o.timestamp === 'string' && o.timestamp ? o.timestamp : new Date().toISOString(),
    source,
    is_override: false,
    is_stale: Boolean(o.is_stale),
    high_52w_is_live: o.high_52w_is_live === undefined ? undefined : Boolean(o.high_52w_is_live),
    extended_price: extPrice,
    extended_change_pct: extChg,
    extended_session: extSess,
    extended_hours_supported: Boolean(o.extended_hours_supported && extPrice !== null && extSess !== null),
    rth_session_ready: o.rth_session_ready === undefined ? undefined : Boolean(o.rth_session_ready),
    is_halted: Boolean(o.is_halted),
  }
}

export function parseLiveQuoteBatch(msg: unknown): LiveQuoteBatch | null {
  if (!msg || typeof msg !== 'object') return null
  const o = msg as Record<string, unknown>
  if (o.type !== 'quotes') return null
  if (o.market !== 'US' && o.market !== 'TW') return null
  if (o.tier !== 'live' && o.tier !== 'sim') return null
  if (!Array.isArray(o.quotes)) return null
  const quotes: Quote[] = []
  for (const raw of o.quotes) {
    const parsed = parseQuoteRow(raw)
    if (parsed) quotes.push(parsed)
  }
  if (quotes.length === 0) return null
  return { market: o.market, tier: o.tier, quotes }
}

function hasOverride(overrides: Record<string, number> | undefined, sym: string): boolean {
  return Boolean(overrides && Object.prototype.hasOwnProperty.call(overrides, sym))
}

export function patchWatchlistWithQuotes(
  prev: WatchlistItem[],
  bySymbol: Map<string, Quote>,
  overrides?: Record<string, number>
): { next: WatchlistItem[]; changed: boolean } {
  let changed = false
  const next = prev.map((item) => {
    if (item.is_custom_etf || item.category === 'custom_etf') return item
    const sym = item.symbol.toUpperCase()
    if (hasOverride(overrides, sym)) return item
    const q = bySymbol.get(sym)
    if (!q) return item
    const nextHigh = q.high_52w_is_live ? q.high_52w : item.high_52w > 0 ? Math.max(item.high_52w, q.price) : q.high_52w
    const nextLow =
      q.high_52w_is_live
        ? q.low_52w
        : item.low_52w > 0
        ? Math.min(item.low_52w, q.price)
        : q.low_52w
    const nextDd =
      nextHigh > 0 ? round2(((q.price - nextHigh) / nextHigh) * 100) : q.drawdown_pct
    const nextStale = Boolean(q.is_stale)
    if (
      item.price === q.price &&
      item.change_pct === q.change_pct &&
      item.high_52w === nextHigh &&
      item.low_52w === nextLow &&
      item.drawdown_pct === nextDd &&
      item.source === q.source &&
      Boolean(item.is_stale) === nextStale &&
      !item.quote_unavailable
    ) {
      return item
    }
    changed = true
    return {
      ...item,
      price: q.price,
      change_pct: q.change_pct,
      high_52w: nextHigh,
      low_52w: nextLow,
      drawdown_pct: nextDd,
      source: q.source,
      is_stale: nextStale,
      quote_unavailable: false,
      is_simulated_override: false,
    }
  })
  return { next: changed ? next : prev, changed }
}

function patchGlobalLiveSummary(
  gls: GlobalLiveSummary | undefined,
  accountId: string,
  holdingsDeltaNative: number,
  isTw: boolean,
  fxRate: number
): GlobalLiveSummary | undefined {
  if (!gls || gls.degraded || holdingsDeltaNative === 0) return gls
  if (gls.total_net_worth_usd === null || gls.total_holdings_value_usd === null) return gls
  const rate =
    gls.usd_twd_rate != null && gls.usd_twd_rate > 0
      ? gls.usd_twd_rate
      : fxRate > 0
      ? fxRate
      : 32.5
  const deltaUsd = isTw ? round2(holdingsDeltaNative / rate) : round2(holdingsDeltaNative)
  const deltaTwd = isTw ? round2(holdingsDeltaNative) : round2(holdingsDeltaNative * rate)
  const nextTotalNetUsd = round2(gls.total_net_worth_usd + deltaUsd)
  const nextTotalNetTwd =
    gls.total_net_worth_twd != null ? round2(gls.total_net_worth_twd + deltaTwd) : round2(nextTotalNetUsd * rate)
  const nextTotalHoldUsd = round2(gls.total_holdings_value_usd + deltaUsd)
  const nextUsNet =
    !isTw && gls.us_live_net_worth_usd != null
      ? round2(gls.us_live_net_worth_usd + holdingsDeltaNative)
      : gls.us_live_net_worth_usd
  const nextTwNet =
    isTw && gls.tw_live_net_worth_twd != null
      ? round2(gls.tw_live_net_worth_twd + holdingsDeltaNative)
      : gls.tw_live_net_worth_twd
  const nextLiveAccounts = gls.live_accounts?.map((a) => {
    if (a.account_id !== accountId || a.net_worth_native === null || a.holdings_value_native === null) return a
    const nwNative = round2(a.net_worth_native + holdingsDeltaNative)
    const holdNative = round2(a.holdings_value_native + holdingsDeltaNative)
    const nwUsd = a.net_worth_usd !== null ? round2(a.net_worth_usd + deltaUsd) : null
    const nwTwd = a.net_worth_twd !== null ? round2(a.net_worth_twd + deltaTwd) : null
    const holdUsd = a.holdings_value_usd !== null ? round2(a.holdings_value_usd + deltaUsd) : null
    return {
      ...a,
      net_worth_native: nwNative,
      holdings_value_native: holdNative,
      net_worth_usd: nwUsd,
      net_worth_twd: nwTwd,
      holdings_value_usd: holdUsd,
    }
  })
  return {
    ...gls,
    total_net_worth_usd: nextTotalNetUsd,
    total_net_worth_twd: nextTotalNetTwd,
    us_live_net_worth_usd: nextUsNet,
    tw_live_net_worth_twd: nextTwNet,
    total_holdings_value_usd: nextTotalHoldUsd,
    ...(nextLiveAccounts ? { live_accounts: nextLiveAccounts } : {}),
  }
}

export function patchDashboardWithQuotes(
  prev: DashboardSnapshot | null,
  bySymbol: Map<string, Quote>
): { next: DashboardSnapshot | null; changed: boolean } {
  if (!prev) return { next: prev, changed: false }
  const overrides = prev.price_overrides
  let changed = false
  let manualDelta = 0
  let botDelta = 0
  let wideDelta = 0
  let coreDelta = 0

  const nextManual: ManualPositionItem[] = (prev.manual_positions || []).map((pos) => {
    const sym = pos.symbol.toUpperCase()
    if (hasOverride(overrides, sym)) return pos
    const q = bySymbol.get(sym)
    if (!q) return pos
    const hadLiveVal = pos.current_price !== null && !pos.quote_unavailable
    const newMv = round2(pos.shares * q.price)
    const newPnl = pos.shares > 0 ? round2(newMv - pos.total_cost_basis) : 0
    const newPnlPct = pos.total_cost_basis > 0 ? round2((newPnl / pos.total_cost_basis) * 100) : 0
    if (
      pos.current_price === q.price &&
      pos.change_pct === q.change_pct &&
      pos.market_value_usd === newMv &&
      !pos.quote_unavailable
    ) {
      return pos
    }
    changed = true
    if (hadLiveVal) {
      manualDelta += newMv - pos.market_value_usd
    }
    return {
      ...pos,
      current_price: q.price,
      change_pct: q.change_pct,
      quote_unavailable: false,
      market_value_usd: newMv,
      unrealized_pnl_usd: newPnl,
      unrealized_pnl_pct: newPnlPct,
    }
  })

  const nextBots: BotItem[] = (prev.bots || []).map((bot) => {
    if (bot.custom_etf_id) return bot
    const sym = bot.symbol.toUpperCase()
    if (hasOverride(overrides, sym)) return bot
    const q = bySymbol.get(sym)
    if (!q) return bot
    const hadLiveVal = bot.current_price != null && !bot.quote_unavailable
    const newMv = round2(bot.total_shares * q.price)
    const newPnl = bot.total_shares > 0 ? round2(newMv - bot.total_cost_basis) : 0
    const newPnlPct = bot.total_cost_basis > 0 ? round2((newPnl / bot.total_cost_basis) * 100) : 0
    const refHigh = Math.max(bot.reference_high || 0, bot.trailing_high_price || 0, q.price)
    const nextDd = refHigh > 0 ? round2(((q.price - refHigh) / refHigh) * 100) : bot.drawdown_from_high_pct
    if (
      bot.current_price === q.price &&
      bot.change_pct === q.change_pct &&
      bot.market_value_usd === newMv &&
      !bot.quote_unavailable
    ) {
      return bot
    }
    changed = true
    if (hadLiveVal) {
      const d = newMv - (bot.market_value_usd || 0)
      botDelta += d
      if (bot.strategy_type === 'wide_grid') wideDelta += d
      else coreDelta += d
    }
    return {
      ...bot,
      current_price: q.price,
      change_pct: q.change_pct,
      quote_unavailable: false,
      market_value_usd: newMv,
      unrealized_pnl_usd: newPnl,
      unrealized_pnl_pct: newPnlPct,
      drawdown_from_high_pct: nextDd,
    }
  })

  if (!changed) return { next: prev, changed: false }

  const holdingsDelta = round2(manualDelta + botDelta)
  const nextSummary =
    holdingsDelta !== 0
      ? {
          ...prev.summary,
          manual_positions_market_value_usd: round2(prev.summary.manual_positions_market_value_usd + manualDelta),
          bot_holdings_value_usd: round2(prev.summary.bot_holdings_value_usd + botDelta),
          wide_grid_market_value_usd: round2(prev.summary.wide_grid_market_value_usd + wideDelta),
          core_stock_market_value_usd: round2(prev.summary.core_stock_market_value_usd + coreDelta),
          total_holdings_value_usd: round2(prev.summary.total_holdings_value_usd + holdingsDelta),
          total_net_worth_usd: round2(prev.summary.total_net_worth_usd + holdingsDelta),
          total_unrealized_pnl_usd: round2(prev.summary.total_unrealized_pnl_usd + holdingsDelta),
        }
      : prev.summary

  const acctId = prev.account?.account_id || prev.broker.broker_type
  const isTw = isTwAccount(acctId)
  const isLive = Boolean(prev.account?.is_live)
  const nextGls =
    isLive && holdingsDelta !== 0
      ? patchGlobalLiveSummary(prev.global_live_summary, acctId, holdingsDelta, isTw, prev.summary.usd_twd_rate)
      : prev.global_live_summary

  const nextCombinedCapital =
    isLive && nextGls && !nextGls.degraded && holdingsDelta !== 0
      ? isTw
        ? nextGls.total_net_worth_twd
        : nextGls.total_net_worth_usd
      : null
  const nextPools =
    nextCombinedCapital != null
      ? {
          ...prev.pools,
          total_capital_usd: nextCombinedCapital,
        }
      : prev.pools

  return {
    next: {
      ...prev,
      manual_positions: nextManual,
      bots: nextBots,
      summary: nextSummary,
      pools: nextPools,
      global_live_summary: nextGls,
    },
    changed: true,
  }
}

export function mergeQuoteWithLive(
  fetched: Quote | null,
  liveEntry: TimedLiveQuote | null,
  nowMs: number = Date.now()
): Quote | null {
  if (!liveEntry) return fetched
  const live = liveEntry.quote
  const liveAgeMs = Math.max(0, nowMs - liveEntry.receivedAtMs)
  // Audit P2-2: On symbol switch (REST quote not yet loaded), NEVER return a stale or >60s-old cached WS quote
  // so RightTradePanel's one-shot limit price prefill never locks onto an old price!
  if (!fetched) {
    if (live.is_stale || liveAgeMs > LIVE_QUOTE_UNBACKED_MAX_AGE_MS) return null
    return live
  }
  if (fetched.is_override) return fetched
  if (fetched.symbol.toUpperCase() !== live.symbol.toUpperCase()) return fetched

  const fetchedTs = Date.parse(fetched.timestamp || '')
  const liveTs = Date.parse(live.timestamp || '')
  const fetchedValidTs = Number.isFinite(fetchedTs)
  const liveValidTs = Number.isFinite(liveTs)
  const preferLive =
    (!live.is_stale && Boolean(fetched.is_stale)) ||
    (liveValidTs && (!fetchedValidTs || liveTs >= fetchedTs))
  if (!preferLive) return fetched

  const keepFetched52w = !live.high_52w_is_live && Boolean(fetched.high_52w_is_live) && fetched.high_52w > 0
  const high52w = keepFetched52w ? Math.max(fetched.high_52w, live.price) : live.high_52w
  const low52w = keepFetched52w && fetched.low_52w > 0 ? Math.min(fetched.low_52w, live.price) : live.low_52w
  const drawdownPct = high52w > 0 ? round2(((live.price - high52w) / high52w) * 100) : live.drawdown_pct

  return {
    ...fetched,
    ...live,
    high_52w: high52w,
    low_52w: low52w,
    drawdown_pct: drawdownPct,
    high_52w_is_live: keepFetched52w ? true : live.high_52w_is_live,
  }
}
