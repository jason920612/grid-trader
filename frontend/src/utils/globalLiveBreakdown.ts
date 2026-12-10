import type { CurrencyType, GlobalLiveAccountBreakdown } from '../types'
import { fmtMoney, fmtNativeTwd, fmtUsd } from './format.ts'

export const HIDDEN_AMOUNT = '****'
export const HIDDEN_PCT = '--%'
const MISSING = '—'

/** Every amount in the breakdown goes through here, so `hideBalance` cannot miss one. */
export function maskedMoney(
  value: number | null | undefined,
  currency: CurrencyType,
  hideBalance: boolean,
  decimals?: number
): string {
  if (hideBalance) return HIDDEN_AMOUNT
  if (value == null || !Number.isFinite(value)) return MISSING
  return fmtMoney(value, currency, decimals)
}

/** The account's net worth in the other currency: USD for TW accounts, NT$ for US accounts. */
export function maskedAltNetWorth(acct: GlobalLiveAccountBreakdown, hideBalance: boolean): string {
  return acct.currency === 'TWD'
    ? maskedMoney(acct.net_worth_usd, 'USD', hideBalance, 0)
    : maskedMoney(acct.net_worth_twd, 'TWD', hideBalance)
}

/** A USD aggregate shown as NT$ with its USD value. */
export function maskedUsdAggregate(
  usd: number | null | undefined,
  fxRate: number,
  hideBalance: boolean
): { twd: string; usd: string } {
  if (hideBalance) return { twd: HIDDEN_AMOUNT, usd: HIDDEN_AMOUNT }
  if (usd == null || !Number.isFinite(usd)) return { twd: MISSING, usd: MISSING }
  return { twd: fmtNativeTwd(usd * fxRate), usd: fmtUsd(usd, 0) }
}

export function maskedShare(sharePct: number | null | undefined, hideBalance: boolean): string {
  if (hideBalance) return HIDDEN_PCT
  return sharePct == null ? MISSING : `${sharePct.toFixed(1)}%`
}

/** Progress bar width; 0 while hidden, because the bar length would reveal the ratio. */
export function shareBarWidth(sharePct: number | null | undefined, hideBalance: boolean): number {
  if (hideBalance || sharePct == null) return 0
  return Math.min(Math.max(sharePct, 0), 100)
}

export function isUnreadable(acct: GlobalLiveAccountBreakdown): boolean {
  return Boolean(acct.summary_error) || acct.net_worth_native == null
}

/** Raw read errors can quote ledger content (shares, prices), so they are hidden together with the amounts. */
export function maskedReadError(acct: GlobalLiveAccountBreakdown, hideBalance: boolean): string {
  if (hideBalance) return '帳本讀取異常（顯示金額後可查看原因）'
  return acct.summary_error || '實盤帳本淨值無法讀取'
}

/** Not connected and without any money yet, e.g. US live before its API access is granted. */
export function isPendingActivation(acct: GlobalLiveAccountBreakdown): boolean {
  return (
    !isUnreadable(acct) &&
    !acct.connected &&
    acct.positions_count === 0 &&
    Math.abs(acct.net_worth_native ?? 0) < 0.01
  )
}

export function pendingHint(acct: GlobalLiveAccountBreakdown): string | null {
  if (!isPendingActivation(acct)) return null
  return acct.has_credentials
    ? '尚未同步：連線後資金會自動計入全域加總'
    : '待開通：API 開通並設定金鑰後，資金會自動計入全域加總'
}

export type LiveBadgeTone = 'ok' | 'muted' | 'warn' | 'danger'

export interface LiveBadge {
  text: string
  tone: LiveBadgeTone
}

export function liveAccountBadges(acct: GlobalLiveAccountBreakdown): LiveBadge[] {
  const badges: LiveBadge[] = []
  const unreadable = isUnreadable(acct)
  if (unreadable) badges.push({ text: '讀取異常', tone: 'danger' })
  if (acct.kill_switch) badges.push({ text: '急停中', tone: 'danger' })
  else if (acct.kill_switch_unknown) badges.push({ text: '急停狀態未知', tone: 'warn' })
  // Connection, balance and valuation flags of an unreadable ledger are placeholders, not facts
  if (unreadable) return badges

  if (acct.connected) badges.push({ text: '已連線', tone: 'ok' })
  else if (!acct.has_credentials) {
    badges.push({ text: isPendingActivation(acct) ? '未設金鑰・待開通' : '未設金鑰', tone: 'muted' })
  }
  else badges.push({ text: '未連線', tone: 'warn' })

  if (acct.balance_unconfirmed && !isPendingActivation(acct)) {
    badges.push({ text: '未確認餘額', tone: 'warn' })
  }
  if (acct.valuation_incomplete) badges.push({ text: '部分持倉異常', tone: 'warn' })
  if (acct.valuation_uses_cost_fallback) badges.push({ text: '含成本估值', tone: 'warn' })
  if (acct.valuation_stale) badges.push({ text: '報價非即時', tone: 'warn' })
  return badges
}

/** Unreadable accounts first (they need attention), then by net worth; ties keep the server's order. */
export function sortLiveAccounts(
  accounts: readonly GlobalLiveAccountBreakdown[]
): GlobalLiveAccountBreakdown[] {
  return [...accounts].sort((a, b) => {
    const unreadable = Number(isUnreadable(b)) - Number(isUnreadable(a))
    return unreadable || (b.net_worth_usd ?? 0) - (a.net_worth_usd ?? 0)
  })
}

/** Cash and holdings always; the other pools only when they hold something. */
export function accountSplit(
  acct: GlobalLiveAccountBreakdown
): { label: string; value: number | null }[] {
  return [
    { label: '可用現金', value: acct.broker_cash_native },
    { label: '持倉市值', value: acct.holdings_value_native },
    ...[
      { label: '抽水池', value: acct.skimmed_cash_pool_native },
      { label: '預備金', value: acct.emergency_cash_native },
      { label: acct.market === 'TW' ? '現金停泊' : 'SGOV 停泊', value: acct.sgov_parked_native },
    ].filter((p) => Boolean(p.value)),
  ]
}
