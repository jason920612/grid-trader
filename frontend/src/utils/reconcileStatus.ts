import type { AccountReconciliation, DashboardSnapshot } from '../types'
import { orderNotice } from './orderNotice.ts'

const pendingPositions = '庫存待券商確認，系統將自動重查。請核對成交與餘額。'
const unavailable = '尚未取得最新對帳結果。請檢查券商連線，重新同步後再核對庫存與餘額。'
const pendingCash = '交割與可用餘額待確認，請稍後重試對帳。'

export type DashboardRefresh = (report?: AccountReconciliation | null) => Promise<void>

export function reconciliationPending(report?: AccountReconciliation) {
  return report?.status === 'unavailable' || report?.status === 'unverified' ||
    report?.positions_verified === false || report?.cash?.status === 'unverified' ||
    report?.cash?.status === 'unavailable'
}

// A sync response may lack dashboard-only warnings. Keep those, never old cash or matches.
export function applySyncReport(dashboard: DashboardSnapshot, report: AccountReconciliation | null): DashboardSnapshot {
  const previous = dashboard.reconciliation
  const next: AccountReconciliation = report ?? {
    status: 'unavailable', positions_verified: false, last_sync_at: null,
    open_orders_count: previous?.open_orders_count ?? 0, mismatches: [], message: unavailable,
  }
  return {
    ...dashboard,
    reconciliation: {
      ...next,
      last_sync_at: next.last_sync_at ?? previous?.last_sync_at ?? null,
      corrupt_bots_count: previous?.corrupt_bots_count ?? next.corrupt_bots_count,
      corrupt_manual_positions_count: previous?.corrupt_manual_positions_count ?? next.corrupt_manual_positions_count,
      corrupt_manual_positions_warning: previous?.corrupt_manual_positions_warning ?? next.corrupt_manual_positions_warning,
      corrupt_custom_etfs_count: previous?.corrupt_custom_etfs_count ?? next.corrupt_custom_etfs_count,
      corrupt_custom_etfs_warning: previous?.corrupt_custom_etfs_warning ?? next.corrupt_custom_etfs_warning,
      paper_demo_warning: previous?.paper_demo_warning ?? next.paper_demo_warning,
    },
  }
}

// A cached dashboard cannot turn a failed sync green. Require a later report for the same account.
export function reconcileDashboard(previous: DashboardSnapshot | null, next: DashboardSnapshot) {
  const before = previous?.reconciliation
  const after = next.reconciliation
  if (!before || !reconciliationPending(before) || reconciliationPending(after)) return next
  const previousAccount = previous?.account?.account_id ?? previous?.broker?.broker_type
  if (previousAccount !== (next.account?.account_id ?? next.broker?.broker_type)) return next
  if (after?.last_sync_at && (!before.last_sync_at || Date.parse(after.last_sync_at) > Date.parse(before.last_sync_at))) {
    return next
  }
  return applySyncReport(next, before)
}

export function reconcileStatus(recon: AccountReconciliation | undefined, isPaperAccount: boolean) {
  const pending = reconciliationPending(recon)
  const isPositionsUnverified = !isPaperAccount && (recon?.positions_verified === false ||
    (recon?.positions_verified !== true && (recon?.status === 'unavailable' || recon?.status === 'unverified')))
  const cash = recon?.cash
  const reconCashDiff = cash?.supported && cash.status === 'mismatch'
    ? (cash.adjusted_diff_usd ?? cash.diff_usd ?? 0)
    : 0
  const surplusWithoutMismatch =
    recon?.status === 'mismatch' &&
    recon.mismatches?.length === 0 &&
    !recon.needs_review_count &&
    !recon.corrupt_bots_count &&
    !recon.corrupt_manual_positions_count &&
    !recon.corrupt_custom_etfs_count &&
    reconCashDiff > 0
  const hasCashSurplusOnly = !pending && surplusWithoutMismatch
  const showCashDeficitDetails = reconCashDiff < 0
  const showReconMismatchBanner = recon?.status === 'mismatch' && !surplusWithoutMismatch
  const isCashUnverified = cash?.status === 'unverified' || cash?.status === 'unavailable'
  const showPendingBanner = pending && !showReconMismatchBanner && recon?.status !== 'paper_simulated'
  const isFallbackActive = !pending && recon?.status !== 'mismatch' && Boolean(cash?.settlement_fallback)
  const indicator = pending && recon?.status !== 'paper_simulated'
    ? 'animate-pulse bg-amber-400'
    : showReconMismatchBanner
      ? 'animate-pulse bg-[#F23645]'
      : isFallbackActive
        ? 'bg-sky-400'
        : recon?.status === 'matched' || hasCashSurplusOnly ? 'bg-[#00B578]' : 'bg-[#5E6673]'

  let message = orderNotice(recon?.message, undefined, '')
  if (pending && recon?.status !== 'paper_simulated') {
    const fallback = recon?.status === 'unavailable' ? unavailable : isPositionsUnverified ? pendingPositions : pendingCash
    if (!message || /(?<!不)(?:一致|正常)|已(?:自動)?對齊|已完成對帳|對帳完成|已驗證|已核對無誤/.test(message)) message = fallback
    else if (isPositionsUnverified && !message.includes('庫存')) message = '庫存待券商確認。' + message
    if (!/請|自動重/.test(message)) message += ' 請重新同步並核對庫存與餘額。'
  } else if (!message) {
    if (showReconMismatchBanner) message = '券商對帳有差異，請核對庫存、成交和餘額。'
    else if (isPaperAccount) message = '模擬盤本機撮合，免外部券商對帳'
    else message = recon?.status === 'matched' ? '券商對帳一致。' : '券商委託／庫存／資金對帳待確認，請稍後同步。'
  }
  return {
    reconCashDiff, hasCashSurplusOnly, showCashDeficitDetails, showReconMismatchBanner,
    isPositionsUnverified, isCashUnverified, showPendingBanner, isFallbackActive, indicator, message,
  }
}
