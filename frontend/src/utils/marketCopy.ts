// Market / account-kind aware copy shared by every view: TW never reads US wording, US never reads TW wording,
// paper never claims a broker, SinoPac simulation never claims real money, IBKR never mentions 永豐.
import type { BrokerType, MarketType } from '../types'
import { isLiveAccount, isPaperAccount, isSimAccount } from './format.ts'

/** Short human label of an account (never the raw id such as `shioaji_tw_sim`). */
export const ACCOUNT_SHORT_LABEL: Record<BrokerType, string> = {
  paper: '美股紙上模擬',
  shioaji_sim: '永豐美股模擬',
  shioaji_live: '永豐美股實盤',
  ibkr: 'IBKR 美股',
  paper_tw: '台股紙上模擬',
  shioaji_tw_sim: '永豐台股模擬',
  shioaji_tw_live: '永豐台股實盤',
}

export function accountShortLabel(id?: BrokerType | null): string {
  return id ? ACCOUNT_SHORT_LABEL[id] ?? id : ''
}

/** Where to double-check an ambiguous order. The SinoPac app only shows real SinoPac orders. */
export function brokerAppName(id?: BrokerType | null): string {
  if (id === 'ibkr') return 'IBKR 交易平台'
  if (isLiveAccount(id)) return '永豐大戶投 App'
  return ''
}

/** "歷史委託與永豐大戶投 App" on live SinoPac, "歷史委託與 IBKR 交易平台" on IBKR, "歷史委託" elsewhere. */
export function orderCheckPlace(id?: BrokerType | null): string {
  const app = brokerAppName(id)
  return app ? `歷史委託與${app}` : '歷史委託'
}

/** Who fills / rejects orders: paper fills are a local simulation, never a broker. */
export function brokerWord(id?: BrokerType | null): string {
  return isPaperAccount(id) ? '模擬撮合' : '券商'
}

/** The cash pool: simulated cash (paper + SinoPac simulation) is never a real settlement account. */
export function cashPoolLabel(id?: BrokerType | null): string {
  return isSimAccount(id) ? '模擬交割戶' : '交割戶'
}

export function cashCurrencyZh(market: MarketType): string {
  return market === 'TW' ? '台幣' : '美元'
}

export function settlementLabel(market: MarketType): string {
  return market === 'TW' ? 'T+2' : 'T+1'
}

/** Example tickers for placeholders / empty states. */
export function tickerExamples(market: MarketType): string {
  return market === 'TW' ? '0050 / 006208 / 2330' : 'SMH / GRID / QQQM'
}

/** One-line description of how a bot's orders reach the market. */
export function botExecutionRule(market: MarketType, opts: { isEtf?: boolean } = {}): string {
  if (opts.isEtf) return '觸及淨值才送出整籃委託'
  return market === 'TW'
    ? '08:30 起於今日漲跌停範圍內的有效買點與 TP1／TP2 直接掛 ROD 限價單（整股＋零股一次送齊），收盤未成交次一交易日自動重掛'
    : '軟體觸價才送出 DAY 限價單，不預先掛滿買單佔用購買力'
}

/** When a queued (off-hours) intent goes out. */
export function queuedExecution(market: MarketType, opts: { isPaper?: boolean } = {}): string {
  if (market === 'TW') return `08:30 起掛出${opts.isPaper ? '模擬' : '真實'} ROD 限價單`
  return '美股開盤緩衝後送出限價單'
}

/** Fallback label for "next execution" when the backend did not provide one. */
export function nextExecutionFallback(market: MarketType): string {
  return market === 'TW' ? '次一交易日 08:30' : '下次美股開盤'
}

/** Header of the market-session pill. */
export function sessionTradingLabel(
  market: MarketType,
  s: { is_preopen_auction?: boolean; is_closing_auction?: boolean } = {}
): string {
  if (market !== 'TW') return '美股正規盤中'
  if (s.is_preopen_auction) return '台股盤前集合競價'
  if (s.is_closing_auction) return '台股收盤集合競價'
  return '台股盤中交易'
}

/** Suffix after the next execution time while the market is closed. */
export function offHoursActionSuffix(market: MarketType): string {
  return market === 'TW' ? '起掛 ROD' : '補償'
}

/** A bot waiting at a buy point: TW buy points rest as real orders, US buy points are watched by software. */
export function waitingBuyLabel(market: MarketType): string {
  return market === 'TW' ? '掛單待買' : '盯盤待機'
}

/** Same as `orderCheckPlace` for several accounts at once (e.g. pending unknown orders of different accounts). */
export function orderCheckPlaceForAccounts(ids: readonly string[]): string {
  const apps = Array.from(new Set(ids.map((id) => brokerAppName(id as BrokerType)).filter(Boolean)))
  return apps.length ? `「歷史委託」與${apps.join('／')}` : '「歷史委託」'
}
