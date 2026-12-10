import type { CurrencyType, ETFBasketLeg } from '../types'
import { fmtMoney, fmtPrice } from '../utils/format'

export function EtfBadge() {
  return (
    <span className="shrink-0 whitespace-nowrap rounded bg-violet-500/20 px-1.5 py-0.5 text-[9px] font-bold text-violet-300">
      自組ETF
    </span>
  )
}

interface EtfBasketLegsProps {
  legs: ETFBasketLeg[]
  currency: CurrencyType
  summary?: string
  /** A batch that already traded shows progress (filled / planned) instead of the estimate. */
  fired?: boolean
}

/** Collapsible per-constituent share list of one Custom ETF bot batch / take-profit tier. */
export function EtfBasketLegs({ legs, currency, summary, fired = false }: EtfBasketLegsProps) {
  if (legs.length === 0) return null
  return (
    <details className="mt-1 text-[11px]">
      <summary className="cursor-pointer text-violet-300 hover:text-violet-200">
        {summary || `成分股明細（${legs.length} 檔）`}
      </summary>
      <div className="mt-1 max-h-44 space-y-0.5 overflow-y-auto">
        {legs.map((leg) => {
          const problem = leg.user_hold_date
            ? `已手動撤單，${leg.user_hold_date} 後恢復`
            : leg.halt_reason || leg.last_error
          return (
            <div key={leg.symbol} className="rounded bg-black/25 px-2 py-1 font-mono-num">
              <div className="flex items-center justify-between gap-2">
                <span className="min-w-0 truncate text-[#848E9C]">
                  <b className="text-white">{leg.symbol}</b> {leg.name_zh}
                </span>
                <span className="shrink-0 text-[#EAECEF]">
                  {fired ? `${leg.filled_shares}/${leg.planned_shares}` : leg.planned_shares} 股
                  <span className="ml-1.5 text-[10px] text-[#848E9C]">
                    {leg.filled_value_usd > 0
                      ? `成交 ${fmtMoney(leg.filled_value_usd, currency, 0)}`
                      : `約 ${fmtPrice(leg.est_price, currency)}`}
                  </span>
                </span>
              </div>
              {problem && leg.filled_shares < leg.planned_shares && (
                <div className="break-words text-[10px] text-amber-300">{problem}</div>
              )}
            </div>
          )
        })}
      </div>
    </details>
  )
}
