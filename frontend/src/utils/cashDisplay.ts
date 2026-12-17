import type { AccountReconciliation, AccountSummary, GlobalLiveSummary } from '../types'
import { reconciliationPending } from './reconcileStatus.ts'

export function accountProtection(account: Pick<AccountSummary, 'is_monitored_in_background' | 'kill_switch' |
  'kill_switch_in_memory_only' | 'kill_switch_state' | 'kill_switch_unknown'>) {
  if (account.kill_switch_in_memory_only || account.kill_switch_state === 'on_memory_only') return '急停中（記憶體鎖定）'
  if (account.kill_switch || account.kill_switch_state === 'on') return '急停中'
  if (account.kill_switch_unknown || account.kill_switch_state === 'unknown') return '急停狀態未知'
  return account.is_monitored_in_background ? '背景保護中' : null
}

// Single-account amounts are denominated in the account currency despite the _usd suffix.
export function liveNetWorth(
  global: Pick<GlobalLiveSummary, 'total_net_worth_usd' | 'total_net_worth_twd'> | null,
  native: number, isLive: boolean, isTw: boolean, rate: number
) {
  const validRate = Number.isFinite(rate) && rate > 0
  const usd = global ? global.total_net_worth_usd
    : !isLive ? null : !isTw ? native : validRate ? native / rate : null
  const twd = !global && isLive && isTw ? native
    : global?.total_net_worth_twd ?? (usd != null && validRate ? usd * rate : null)
  return { usd, twd }
}

export function formatMonitorStatusZh(status?: string | null): string {
  const s = (status ?? '').trim().toLowerCase()
  switch (s) {
    case 'healthy':
    case 'ok':
    case 'running':
      return '正常'
    case 'degraded':
      return '連線降級（自動重連中）'
    case 'disconnected':
    case 'offline':
      return '尚未連線'
    case 'stopped':
      return '已停止'
    case 'stale':
      return '監控回報逾時'
    case 'starting':
    case 'initializing':
      return '啟動中'
    case 'reconciling':
      return '對帳確認中'
    case 'recovering':
      return '復原中'
    case 'error':
    case 'failed':
      return '監控異常'
    default:
      return s ? '異常待檢查' : '未知狀態'
  }
}

export function shouldShowTwT0ConfirmAction(
  isTw: boolean,
  reconCash?: { tw_t0_debit_unconfirmed?: boolean } | null
): boolean {
  return Boolean(isTw && reconCash?.tw_t0_debit_unconfirmed)
}

export function isTwT0UnconfirmedError(message?: string | null): boolean {
  const m = message ?? ''
  return m.includes('確認今日交割已完成並同步') || (m.includes('今日台股 T+2') && m.includes('交割'))
}

export function resolveEffectiveFreeCash(opts: {
  brokerCashUsd: number
  stagedBuyReservedUsd?: number
  effectiveFreeCashUsd?: number | null
  cashBlockActive?: boolean
}): number {
  if (opts.cashBlockActive) return 0
  if (opts.effectiveFreeCashUsd != null && Number.isFinite(opts.effectiveFreeCashUsd)) {
    return Math.max(0, opts.effectiveFreeCashUsd)
  }
  return Math.max(0, (opts.brokerCashUsd || 0) - (opts.stagedBuyReservedUsd || 0))
}

export function resolveVerifiedBrokerNetCash(
  reconCash?: { status?: string; effective_broker_cash_usd?: number | null } | null,
  reconciliation?: AccountReconciliation
): number | null {
  if (!reconCash || reconciliationPending(reconciliation)) return null
  if (reconCash.status === 'unverified' || reconCash.status === 'unavailable' || reconCash.status === 'unsupported') return null
  const v = reconCash.effective_broker_cash_usd
  return v != null && Number.isFinite(v) ? v : null
}

export function brokerCashForReview(report?: AccountReconciliation): number | null {
  if (reconciliationPending(report) || report?.cash?.status === 'unsupported') return null
  return report?.cash?.effective_broker_cash_usd ?? report?.cash?.broker_total_cash_usd ?? null
}

export function shouldShowDeficitAckShortcut(opts: {
  isLive: boolean
  antiDefaultBlockCode?: string | null
  cashBlockReason?: string | null
  reconCashStatus?: string | null
  reconCashDiff?: number | null
}): boolean {
  if (!opts.isLive) return false
  if (opts.antiDefaultBlockCode === 'cash_mismatch') return true
  if (opts.reconCashStatus === 'mismatch' && (opts.reconCashDiff ?? 0) < 0) return true
  const reason = opts.cashBlockReason ?? ''
  return reason.includes('低於本機帳本') || reason.includes('資金短少')
}
