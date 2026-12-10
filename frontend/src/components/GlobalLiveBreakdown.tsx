import { useId, type ReactNode } from 'react'
import { AlertTriangle, ChevronDown, ChevronUp } from 'lucide-react'
import type { BrokerType, GlobalLiveAccountBreakdown, GlobalLiveSummary } from '../types'
import {
  accountSplit,
  isPendingActivation,
  isUnreadable,
  liveAccountBadges,
  maskedAltNetWorth,
  maskedMoney,
  maskedReadError,
  maskedShare,
  maskedUsdAggregate,
  pendingHint,
  shareBarWidth,
  sortLiveAccounts,
  type LiveBadgeTone,
} from '../utils/globalLiveBreakdown'
import { useAppDialog } from './AppDialogProvider'

const BADGE_CLS: Record<LiveBadgeTone, string> = {
  ok: 'bg-[#00B578]/15 text-[#00B578]',
  muted: 'bg-[#22252C] text-[#848E9C]',
  warn: 'bg-amber-500/15 text-amber-300',
  danger: 'bg-[#F23645]/20 text-[#FF6B77]',
}

/** Same live-account confirmation as the account switcher, for views that have no overlay of their own. */
export function useConfirmedLiveSwitch(
  onSwitchAccount?: (accountId: BrokerType, confirmLiveSwitch?: boolean) => Promise<void>
) {
  const dialog = useAppDialog()
  if (!onSwitchAccount) return undefined
  return async (accountId: BrokerType, label: string) => {
    const ok = await dialog.confirm({
      title: `確認切換至「${label}」？`,
      message:
        '這是真實資金實盤帳號。切換後送出的網格、手動與自組 ETF 委託都會直接傳送至券商。\n\n目前帳號的機器人與帳本會完整保留。',
      confirmText: '確認進入實盤',
      tone: 'danger',
    })
    if (!ok) return
    // App already reports a failed switch and keeps the current account on screen
    await onSwitchAccount(accountId, true).catch(() => {})
  }
}

interface GlobalLiveBreakdownProps {
  summary: GlobalLiveSummary | null
  fxRate: number
  hideBalance: boolean
  open: boolean
  onOpenChange: (open: boolean) => void
  /** Overview shown inside the toggle button; must not contain interactive elements. */
  children: ReactNode
  toggleClassName?: string
  currentAccountId?: BrokerType
  onSelectAccount?: (accountId: BrokerType, label: string) => void
}

/** Global live net worth overview that expands into one card per live account. */
export function GlobalLiveBreakdown({
  summary,
  fxRate,
  hideBalance,
  open,
  onOpenChange,
  children,
  toggleClassName = '',
  currentAccountId,
  onSelectAccount,
}: GlobalLiveBreakdownProps) {
  const panelId = useId()
  const accounts = summary?.live_accounts ?? []
  // Still loading, or a server that does not send the breakdown yet
  if (!summary || accounts.length === 0) return <div className={toggleClassName}>{children}</div>

  const Chevron = open ? ChevronUp : ChevronDown
  return (
    <div className="w-full min-w-0">
      <button
        type="button"
        aria-expanded={open}
        aria-controls={panelId}
        onClick={() => onOpenChange(!open)}
        className={`cursor-pointer focus-visible:outline-2 focus-visible:outline-offset-2 focus-visible:outline-[#F96A24] ${toggleClassName}`}
      >
        {children}
        <span className="inline-flex shrink-0 items-center gap-0.5 whitespace-nowrap text-[11px] font-semibold text-[#F96A24]">
          {open ? '收合' : '明細'}
          <Chevron aria-hidden className="h-3.5 w-3.5" />
        </span>
      </button>
      <div id={panelId} hidden={!open}>
        {open && (
          <div className="mt-2.5 space-y-2 text-left">
            <SummaryStrip summary={summary} fxRate={fxRate} hideBalance={hideBalance} />
            <div className="grid grid-cols-1 gap-2 md:grid-cols-2">
              {sortLiveAccounts(accounts).map((acct) => (
                <AccountCard
                  key={acct.account_id}
                  acct={acct}
                  hideBalance={hideBalance}
                  isCurrent={acct.account_id === currentAccountId}
                  onSelectAccount={onSelectAccount}
                />
              ))}
            </div>
          </div>
        )}
      </div>
    </div>
  )
}

function SummaryStrip({
  summary,
  fxRate,
  hideBalance,
}: {
  summary: GlobalLiveSummary
  fxRate: number
  hideBalance: boolean
}) {
  const pools = [
    { label: '可用現金', usd: summary.broker_cash_usd },
    { label: '持倉市值', usd: summary.total_holdings_value_usd },
    { label: '抽水池', usd: summary.skimmed_cash_pool_usd },
    { label: '預備金', usd: summary.emergency_cash_usd },
    ...(summary.sgov_parked_usd ? [{ label: '短債／現金停泊', usd: summary.sgov_parked_usd }] : []),
  ]
  return (
    <div className="rounded-xl border border-[#22252C] bg-[#0D0F13] px-3 py-2.5">
      <div className="flex flex-wrap items-center justify-between gap-x-2 text-[10px] text-[#848E9C]">
        <span>全部實盤合併（{summary.accounts_count} 個帳號）</span>
        <span className="font-mono-num">匯率 1 USD = {fxRate.toFixed(2)} TWD</span>
      </div>
      <div
        className={`mt-2 grid grid-cols-2 gap-x-3 gap-y-2 font-mono-num ${
          pools.length > 4 ? 'sm:grid-cols-5' : 'sm:grid-cols-4'
        }`}
      >
        {pools.map((p) => {
          const amount = maskedUsdAggregate(p.usd, fxRate, hideBalance)
          return (
            <div key={p.label} className="min-w-0">
              <div className="text-[10px] text-[#848E9C]">{p.label}</div>
              <div className="break-words text-xs font-semibold text-white">{amount.twd}</div>
              <div className="break-words text-[10px] text-[#848E9C]">≈ {amount.usd}</div>
            </div>
          )
        })}
      </div>
      {summary.total_net_worth_usd === null && (
        <div className="mt-2 text-[10px] text-amber-300">
          有實盤帳號讀取異常，暫停合併加總；各帳號狀態如下
        </div>
      )}
    </div>
  )
}

function AccountCard({
  acct,
  hideBalance,
  isCurrent,
  onSelectAccount,
}: {
  acct: GlobalLiveAccountBreakdown
  hideBalance: boolean
  isCurrent: boolean
  onSelectAccount?: (accountId: BrokerType, label: string) => void
}) {
  const unreadable = isUnreadable(acct)
  const pending = isPendingActivation(acct)
  const hint = pendingHint(acct)
  return (
    <div
      className={`flex min-w-0 flex-col rounded-xl border bg-[#16181D] px-3 py-2.5 ${
        unreadable ? 'border-[#F23645]/45' : pending ? 'border-dashed border-[#2B2F36]' : 'border-[#22252C]'
      }`}
    >
      <div className="flex items-start justify-between gap-2">
        <div className="min-w-0">
          <div className="flex items-center gap-1.5">
            <span className="truncate text-xs font-bold text-white">{acct.label}</span>
            <span className="shrink-0 rounded bg-[#22252C] px-1 py-0.5 font-mono-num text-[9px] text-[#B7BDC6]">
              {acct.market === 'TW' ? '台股' : '美股'} {acct.currency}
            </span>
          </div>
          <div className="mt-1 flex flex-wrap gap-1">
            {liveAccountBadges(acct).map((b) => (
              <span
                key={b.text}
                className={`rounded px-1.5 py-0.5 text-[9px] font-semibold ${BADGE_CLS[b.tone]}`}
              >
                {b.text}
              </span>
            ))}
          </div>
        </div>
        <div className="shrink-0 text-right font-mono-num">
          {unreadable ? (
            <div className="text-sm font-bold text-amber-300">無法讀取</div>
          ) : (
            <>
              <div className={`text-sm font-bold ${pending ? 'text-[#848E9C]' : 'text-white'}`}>
                {maskedMoney(acct.net_worth_native, acct.currency, hideBalance)}
              </div>
              <div className="text-[10px] text-[#848E9C]">≈ {maskedAltNetWorth(acct, hideBalance)}</div>
            </>
          )}
        </div>
      </div>

      {unreadable ? (
        <div className="mt-2 flex items-start gap-1 text-[10px] text-amber-300">
          <AlertTriangle aria-hidden className="mt-px h-3 w-3 shrink-0" />
          <span className="min-w-0 break-words">{maskedReadError(acct, hideBalance)}</span>
        </div>
      ) : (
        <>
          <div className="mt-2 flex items-center gap-2 font-mono-num text-[10px] text-[#848E9C]">
            <span className="shrink-0">佔比</span>
            <div aria-hidden className="h-1.5 min-w-0 flex-1 overflow-hidden rounded-full bg-[#22252C]">
              <div
                className="h-full rounded-full bg-[#00B578]"
                style={{ width: `${shareBarWidth(acct.share_pct, hideBalance)}%` }}
              />
            </div>
            <span className="shrink-0 text-white">{maskedShare(acct.share_pct, hideBalance)}</span>
          </div>
          {hint ? (
            <div className="mt-2 text-[10px] text-[#848E9C]">{hint}</div>
          ) : (
            <div className="mt-2 flex flex-wrap gap-x-3 gap-y-0.5 font-mono-num text-[10px] text-[#848E9C]">
              {accountSplit(acct).map((p) => (
                <span key={p.label} className="whitespace-nowrap">
                  {p.label}{' '}
                  <span className="text-[#EAECEF]">
                    {maskedMoney(p.value, acct.currency, hideBalance)}
                  </span>
                </span>
              ))}
            </div>
          )}
        </>
      )}

      <div className="mt-auto flex items-center justify-between gap-2 pt-2 text-[10px] text-[#848E9C]">
        <span className="font-mono-num">
          {unreadable
            ? ''
            : `持倉 ${acct.positions_count ?? 0} · 運行機器人 ${acct.active_bots_count ?? 0} · 掛單 ${acct.open_orders_count ?? 0}`}
        </span>
        {isCurrent ? (
          <span className="shrink-0 py-1 font-semibold text-[#B7BDC6]">目前檢視</span>
        ) : (
          onSelectAccount && (
            <button
              type="button"
              aria-label={`切換至${acct.label}`}
              onClick={() => onSelectAccount(acct.account_id, acct.label)}
              className="shrink-0 rounded-lg bg-[#22252C] px-2.5 py-1.5 font-semibold text-[#EAECEF] hover:bg-[#2B2F36]"
            >
              切換至此帳號
            </button>
          )
        )}
      </div>
    </div>
  )
}
