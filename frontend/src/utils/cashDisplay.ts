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
  reconCash?: { status?: string; effective_broker_cash_usd?: number | null } | null
): number | null {
  if (!reconCash) return null
  if (reconCash.status === 'unverified' || reconCash.status === 'unsupported') return null
  const v = reconCash.effective_broker_cash_usd
  return v != null && Number.isFinite(v) ? v : null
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
