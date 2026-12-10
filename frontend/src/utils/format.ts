import type { BotItem, BrokerType, ColorScheme, CurrencyType, MarketType } from '../types'

const TW_ACCOUNT_SET = new Set<BrokerType>(['paper_tw', 'shioaji_tw_sim', 'shioaji_tw_live'])
const PAPER_ACCOUNT_SET = new Set<BrokerType>(['paper', 'paper_tw'])
const LIVE_ACCOUNT_SET = new Set<BrokerType>(['shioaji_live', 'shioaji_tw_live'])
const SIM_ACCOUNT_SET = new Set<BrokerType>(['paper', 'shioaji_sim', 'paper_tw', 'shioaji_tw_sim'])

export function isTwAccount(accountId?: BrokerType | null): boolean {
  return Boolean(accountId && TW_ACCOUNT_SET.has(accountId))
}

export function isPaperAccount(accountId?: BrokerType | null): boolean {
  return Boolean(accountId && PAPER_ACCOUNT_SET.has(accountId))
}

export function isLiveAccount(accountId?: BrokerType | null): boolean {
  return Boolean(accountId && LIVE_ACCOUNT_SET.has(accountId))
}

export function isSimAccount(accountId?: BrokerType | null): boolean {
  return Boolean(accountId && SIM_ACCOUNT_SET.has(accountId))
}

export function accountMarket(accountId?: BrokerType | null): MarketType {
  return isTwAccount(accountId) ? 'TW' : 'US'
}

export function accountCurrency(accountId?: BrokerType | null): CurrencyType {
  return isTwAccount(accountId) ? 'TWD' : 'USD'
}

export function currencySymbol(currency: CurrencyType = 'USD'): string {
  return currency === 'TWD' ? 'NT$' : '$'
}

export function fmtUsd(value: number, decimals = 2): string {
  const abs = Math.abs(value)
  const formatted = abs.toLocaleString('en-US', {
    minimumFractionDigits: decimals,
    maximumFractionDigits: decimals,
  })
  return value < 0 ? `-$${formatted}` : `$${formatted}`
}

export function fmtNativeTwd(twdValue: number, decimals = 0): string {
  const abs = Math.abs(twdValue)
  const formatted = abs.toLocaleString('zh-TW', {
    minimumFractionDigits: decimals,
    maximumFractionDigits: decimals,
  })
  return twdValue < 0 ? `-NT$${formatted}` : `NT$${formatted}`
}

export function fmtTwd(usdValue: number, fxRate = 32.5, decimals = 0): string {
  return fmtNativeTwd(usdValue * fxRate, decimals)
}

export function fmtMoney(
  value: number,
  currency: CurrencyType = 'USD',
  decimals?: number
): string {
  if (currency === 'TWD') {
    return fmtNativeTwd(value, decimals ?? 0)
  }
  return fmtUsd(value, decimals ?? 2)
}

export function fmtPrice(value: number, currency: CurrencyType = 'USD'): string {
  if (currency === 'TWD') {
    return fmtNativeTwd(value, 2)
  }
  return fmtUsd(value, 2)
}

/** Prices of a Custom ETF bot are synthetic NAV points (base 100), not money. */
export function fmtBotPrice(
  bot: Pick<BotItem, 'custom_etf_id'>,
  value: number,
  currency: CurrencyType = 'USD'
): string {
  return bot.custom_etf_id ? `NAV ${value.toFixed(2)}` : fmtPrice(value, currency)
}

export function fmtSignedMoney(
  value: number,
  currency: CurrencyType = 'USD',
  decimals?: number
): string {
  if (value > 0) return `+${fmtMoney(value, currency, decimals)}`
  if (value < 0) return fmtMoney(value, currency, decimals)
  return currency === 'TWD' ? 'NT$0' : '$0.00'
}

export function fmtAltMoney(
  nativeValue: number,
  currency: CurrencyType = 'USD',
  fxRate = 32.5
): string {
  const safeFx = fxRate > 0 ? fxRate : 32.5
  if (currency === 'TWD') {
    return fmtUsd(nativeValue / safeFx, 0)
  }
  return fmtTwd(nativeValue, safeFx, 0)
}

export function fmtBytes(bytes?: number | null): string {
  if (bytes == null || !Number.isFinite(bytes) || bytes < 0) return '—'
  if (bytes >= 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024 * 1024)).toFixed(2)} GB`
  if (bytes >= 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MB`
  if (bytes >= 1024) return `${(bytes / 1024).toFixed(0)} KB`
  return `${Math.round(bytes)} B`
}

export function fmtSignedUsd(value: number, decimals = 2): string {
  if (value > 0) return `+${fmtUsd(value, decimals)}`
  if (value < 0) return fmtUsd(value, decimals)
  return `$0.00`
}

export function fmtSignedPct(value: number, decimals = 2): string {
  const sign = value > 0 ? '+' : ''
  return `${sign}${value.toFixed(decimals)}%`
}

export function fmtShortTime(iso: string): string {
  if (!iso) return '—'
  try {
    const d = new Date(iso)
    return d.toLocaleString('zh-TW', {
      timeZone: 'Asia/Taipei',
      month: '2-digit',
      day: '2-digit',
      hour: '2-digit',
      minute: '2-digit',
      hour12: false,
    })
  } catch {
    return iso.slice(0, 16)
  }
}

export interface MarketColors {
  upText: string
  downText: string
  upBg: string
  downBg: string
  upSolid: string
  downSolid: string
  upHex: string
  downHex: string
  pnlText: (val: number) => string
  pnlBadge: (val: number) => string
}

export function getMarketColors(scheme: ColorScheme): MarketColors {
  const isUS = scheme === 'us'
  // Authentic Pionex emerald (#00B578) & crimson (#F23645)
  const upText = isUS ? 'text-[#00B578]' : 'text-[#F23645]'
  const downText = isUS ? 'text-[#F23645]' : 'text-[#00B578]'
  const upBg = isUS
    ? 'bg-[#00B578]/15 text-[#00B578] border-[#00B578]/30'
    : 'bg-[#F23645]/15 text-[#F23645] border-[#F23645]/30'
  const downBg = isUS
    ? 'bg-[#F23645]/15 text-[#F23645] border-[#F23645]/30'
    : 'bg-[#00B578]/15 text-[#00B578] border-[#00B578]/30'
  const upSolid = isUS
    ? 'bg-[#00B578] hover:bg-[#00C985] text-[#08090B]'
    : 'bg-[#F23645] hover:bg-[#FF4655] text-white'
  const downSolid = isUS
    ? 'bg-[#F23645] hover:bg-[#FF4655] text-white'
    : 'bg-[#00B578] hover:bg-[#00C985] text-[#08090B]'

  return {
    upText,
    downText,
    upBg,
    downBg,
    upSolid,
    downSolid,
    upHex: isUS ? '#00B578' : '#F23645',
    downHex: isUS ? '#F23645' : '#00B578',
    pnlText: (val: number) => (val > 0 ? upText : val < 0 ? downText : 'text-[#848E9C]'),
    pnlBadge: (val: number) =>
      val > 0
        ? upBg
        : val < 0
        ? downBg
        : 'bg-[#1B1D22] text-[#848E9C] border-[#2B2F36]',
  }
}
