import type { BotItem, CurrencyType } from '../types'
import { fmtBotPrice, fmtPrice } from '../utils/format.ts'

const trancheStatusLabels = new Map([
  ['pending', '等待觸價'],
  ['waiting', '等待觸價'],
  ['staged', '預約準備中'],
  ['submitted', '掛單中'],
  ['filled', '已成交'],
  ['cancel_pending', '撤單確認中，系統將自動更新'],
  ['cancelled', '已撤銷'],
  ['needs_review', '待核對，請至委託紀錄確認'],
  ['unknown', '委託確認中，系統將自動對帳'],
])

function trancheStatusLabel(status: string) {
  return trancheStatusLabels.get(status) ?? '狀態更新中'
}

interface PriceLadderProps {
  bot: BotItem
  currency?: CurrencyType
}

export function PriceLadder({ bot, currency = 'USD' }: PriceLadderProps) {
  // The chips are too narrow for the "NAV " prefix
  const priceText = (p: number) => (bot.custom_etf_id ? p.toFixed(2) : fmtPrice(p, currency))
  const buyPrices = bot.tranches
    .map((t) => t.fill_price ?? t.trigger_price)
    .filter((p) => p > 0)
  const sellPrices = bot.tp_tiers
    .map((t) => t.target_price ?? 0)
    .filter((p) => p > 0)

  const hasCurPrice = bot.current_price != null && bot.current_price > 0
  const allPrices = [
    ...(hasCurPrice ? [bot.current_price as number] : []),
    ...buyPrices,
    ...sellPrices,
  ].filter((p) => p > 0)
  if (allPrices.length === 0) return null

  const rawMin = Math.min(...allPrices)
  const rawMax = Math.max(...allPrices)
  const refP = hasCurPrice ? (bot.current_price as number) : rawMax
  const pad = Math.max((rawMax - rawMin) * 0.12, refP * 0.04)
  const minP = rawMin - pad
  const maxP = rawMax + pad
  const span = Math.max(maxP - minP, 0.01)

  const pctOf = (price: number) => Math.max(2, Math.min(98, ((price - minP) / span) * 100))
  const curPos = hasCurPrice ? pctOf(bot.current_price as number) : null

  return (
    <div className="mt-3 rounded-xl border border-slate-800/80 bg-[#0B0E14]/80 px-3 py-2.5">
      <div className="mb-1.5 flex items-center justify-between text-[11px] text-slate-400">
        <span>寬網格價位軌跡（左抄底 → 右停利）</span>
        <span className="font-mono-num text-slate-300">
          現價{' '}
          <strong className="text-amber-400">
            {hasCurPrice ? fmtBotPrice(bot, bot.current_price as number, currency) : '—（無報價）'}
          </strong>
        </span>
      </div>

      {/* Horizontal visual rail */}
      <div className="relative my-3 h-2.5 rounded-full bg-slate-800/90">
        {/* Subtle gradient showing dip zone to profit zone */}
        {curPos !== null && (
          <div
            className="absolute inset-y-0 left-0 rounded-l-full bg-gradient-to-r from-emerald-500/35 to-sky-500/20"
            style={{ width: `${curPos}%` }}
          />
        )}

        {/* Buy tranche dots */}
        {bot.tranches.map((tr) => {
          const p = tr.fill_price ?? tr.trigger_price
          if (!p) return null
          const left = pctOf(p)
          const isFilled = tr.status === 'filled'
          const isStaged = tr.status === 'staged' || tr.status === 'submitted'
          return (
            <div
              key={`b-${tr.index}`}
              title={`買進第 ${tr.index} 批 (${tr.weight_pct}%): ${fmtBotPrice(bot, p, currency)} (${trancheStatusLabel(tr.status)})`}
              className="absolute top-1/2 -translate-x-1/2 -translate-y-1/2"
              style={{ left: `${left}%` }}
            >
              <div
                className={`h-3 w-3 rounded-full border-2 ${
                  isFilled
                    ? 'border-sky-300 bg-sky-500'
                    : isStaged
                    ? 'animate-pulse border-amber-300 bg-amber-400'
                    : 'border-emerald-400 bg-[#0B0E14]'
                }`}
              />
            </div>
          )
        })}

        {/* Take-profit dots */}
        {bot.tp_tiers.map((tp) => {
          if (!tp.target_price || tp.target_price <= 0) return null
          const left = pctOf(tp.target_price)
          const isTrailing = tp.tier === 3
          const isFilled = tp.status === 'filled'
          return (
            <div
              key={`s-${tp.tier}`}
              title={`${tp.label}: ${fmtBotPrice(bot, tp.target_price, currency)}`}
              className="absolute top-1/2 -translate-x-1/2 -translate-y-1/2"
              style={{ left: `${left}%` }}
            >
              <div
                className={`h-3 w-3 rotate-45 border-2 ${
                  isFilled
                    ? 'border-slate-400 bg-slate-500'
                    : isTrailing
                    ? 'border-purple-400 bg-purple-500/40'
                    : 'border-amber-400 bg-[#0B0E14]'
                }`}
              />
            </div>
          )
        })}

        {/* Live price marker */}
        {curPos !== null && (
          <div
            className="absolute top-1/2 z-10 -translate-x-1/2 -translate-y-1/2"
            style={{ left: `${curPos}%` }}
          >
            <div className="h-4 w-1.5 rounded-full bg-amber-400 shadow-[0_0_10px_rgba(245,158,11,0.9)]" />
          </div>
        )}
      </div>

      {/* Compact legend chips */}
      <div className="mt-2 grid grid-cols-3 gap-1.5 text-[11px] sm:grid-cols-6">
        {bot.tranches.map((tr) => (
          <div
            key={`lbl-b-${tr.index}`}
            className={`rounded-lg border px-2 py-1 ${
              tr.status === 'filled'
                ? 'border-sky-500/35 bg-sky-500/10 text-sky-300'
                : tr.status === 'staged' || tr.status === 'submitted'
                ? 'border-amber-500/50 bg-amber-500/15 text-amber-300'
                : 'border-slate-800 bg-slate-900/60 text-slate-400'
            }`}
          >
            <div className="flex items-center justify-between">
              <span>B{tr.index}</span>
              <span className="text-[10px] opacity-80">{tr.weight_pct}%</span>
            </div>
            <div className="font-mono-num font-semibold text-slate-200">
              {priceText(tr.fill_price ?? tr.trigger_price)}
            </div>
          </div>
        ))}
        {bot.tp_tiers.map((tp) => (
          <div
            key={`lbl-s-${tp.tier}`}
            className={`rounded-lg border px-2 py-1 ${
              tp.status === 'filled'
                ? 'border-slate-700 bg-slate-800/70 text-slate-400 line-through'
                : tp.tier === 3 && (tp.status === 'armed' || tp.status === 'exiting')
                ? 'border-purple-500/50 bg-purple-500/15 text-purple-300'
                : 'border-slate-800 bg-slate-900/60 text-slate-400'
            }`}
          >
            <div className="flex items-center justify-between">
              <span>{tp.tier === 3 ? '移動' : `TP${tp.tier}`}</span>
              <span className="text-[10px] opacity-80">
                {tp.tier === 3 ? `-${tp.trailing_drop_pct}%` : `+${tp.target_profit_pct}%`}
              </span>
            </div>
            <div className="font-mono-num font-semibold text-slate-200">
              {tp.target_price ? priceText(tp.target_price) : '待持倉'}
            </div>
          </div>
        ))}
      </div>
    </div>
  )
}
