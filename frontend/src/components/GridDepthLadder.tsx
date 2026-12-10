import type { ReactNode } from 'react'
import { ArrowDownRight, ArrowUpRight } from 'lucide-react'
import type { BotItem, ColorScheme, CurrencyType, TakeProfitTierState, TrancheState } from '../types'
import { estimateEtfTierValue } from '../utils/botInstrument'
import { fmtAltMoney, fmtMoney, fmtPrice, getMarketColors } from '../utils/format'
import type { ClassicGridChartOverlay } from './GridChart'

interface GridDepthLadderProps {
  symbol: string
  currentPrice: number
  priceReady?: boolean
  changePct: number
  fxRate: number
  currency?: CurrencyType
  colorScheme: ColorScheme
  tranches: TrancheState[]
  tpTiers: TakeProfitTierState[]
  classicGridBot?: BotItem | null
  classicGridPreview?: ClassicGridChartOverlay | null
  headerExtra?: ReactNode
  avgCost?: number
  totalShares?: number
  isPreview?: boolean
  approachAlertPct?: number
  proximityStagePct?: number
  /** TW rests real ROD orders at every buy point / TP1-TP2 from 08:30; US stages near the trigger. */
  isTw?: boolean
  onSelectPrice?: (price: number, side?: 'BUY' | 'SELL') => void
  /** Custom ETF: prices are NAV points and amounts are derived from this cost basis, never shares x NAV. */
  etfCostBasis?: number | null
}

export function GridDepthLadder({
  symbol,
  currentPrice,
  priceReady,
  changePct,
  fxRate,
  currency = 'USD',
  colorScheme,
  tranches,
  tpTiers,
  classicGridBot = null,
  classicGridPreview = null,
  headerExtra,
  avgCost = 0,
  totalShares = 0,
  isPreview = false,
  approachAlertPct = 2.5,
  proximityStagePct = 0.8,
  isTw = false,
  onSelectPrice,
  etfCostBasis = null,
}: GridDepthLadderProps) {
  const isEtf = etfCostBasis !== null
  const colors = getMarketColors(colorScheme)
  const hasLivePrice = (priceReady ?? currentPrice > 0) && currentPrice > 0

  // Classic Spot Grid Depth Mode (Preview OR Active Classic Grid Bot)
  const isClassicPreview = Boolean(classicGridPreview && classicGridPreview.gridPrices.length >= 2)
  const activeClassicCfg =
    !isClassicPreview && classicGridBot?.strategy_type === 'classic_grid' && classicGridBot.classic_grid
      ? classicGridBot.classic_grid
      : null
  const isClassicMode = isClassicPreview || Boolean(activeClassicCfg)

  if (isClassicMode) {
    const refPx = hasLivePrice
      ? currentPrice
      : classicGridPreview?.currentPrice ?? classicGridBot?.current_price ?? 0

    type ClassicRow = {
      key: string
      price: number
      qty: number
      tag: string
      activeOrder: boolean
      held: boolean
      levelNo: number
    }

    const classicSells: ClassicRow[] = []
    const classicBuys: ClassicRow[] = []

    if (isClassicPreview && classicGridPreview) {
      const prices = classicGridPreview.gridPrices
      const perSh = classicGridPreview.perGridShares ?? 0
      const willInitBuy = classicGridPreview.initialBuyEnabled !== false
      for (let i = 0; i < prices.length - 1; i++) {
        const bp = prices[i]
        const sp = prices[i + 1]
        if (bp >= refPx && sp > refPx) {
          if (willInitBuy) {
            classicSells.push({
              key: `cgp-s-${i}`,
              price: sp,
              qty: perSh,
              tag: `賣#${i + 1}`,
              activeOrder: false,
              held: true,
              levelNo: i + 1,
            })
          } else {
            // P2-14: pure dip-buy mode does NOT buy initial shares -> upper slots are idle buy-on-dip levels!
            classicBuys.push({
              key: `cgp-b-${i}`,
              price: bp,
              qty: perSh,
              tag: `純低接#${i + 1}`,
              activeOrder: false,
              held: false,
              levelNo: i + 1,
            })
          }
        } else if (bp < refPx) {
          classicBuys.push({
            key: `cgp-b-${i}`,
            price: bp,
            qty: perSh,
            tag: `買#${i + 1}`,
            activeOrder: false,
            held: false,
            levelNo: i + 1,
          })
        }
      }
    } else if (activeClassicCfg) {
      for (const lv of activeClassicCfg.levels) {
        const isHeld = lv.holding_shares > 0
        const hasSell = Boolean(lv.active_sell_order_id)
        const hasBuy = Boolean(lv.active_buy_order_id)
        if (isHeld || hasSell) {
          classicSells.push({
            key: `cg-s-${lv.index}`,
            price: lv.sell_price,
            qty: isHeld ? lv.holding_shares : activeClassicCfg.per_grid_shares,
            tag: hasSell ? '掛賣中' : `賣#${lv.index + 1}`,
            activeOrder: hasSell,
            held: isHeld,
            levelNo: lv.index + 1,
          })
        } else if (hasBuy || lv.buy_price < refPx || refPx <= 0) {
          classicBuys.push({
            key: `cg-b-${lv.index}`,
            price: lv.buy_price,
            qty: activeClassicCfg.per_grid_shares,
            tag: hasBuy ? '掛買中' : `買#${lv.index + 1}`,
            activeOrder: hasBuy,
            held: false,
            levelNo: lv.index + 1,
          })
        }
      }
    }

    classicSells.sort((a, b) => b.price - a.price)
    classicBuys.sort((a, b) => b.price - a.price)

    const totalGrids = isClassicPreview
      ? Math.max((classicGridPreview?.gridPrices.length ?? 1) - 1, 1)
      : Math.max(activeClassicCfg?.grid_count ?? 1, 1)
    const heldGrids = isClassicPreview
      ? classicSells.length
      : (activeClassicCfg?.levels || []).filter((lv) => lv.holding_shares > 0).length
    const sellRatio = Math.min(100, Math.round((heldGrids / totalGrids) * 100))
    const buyRatio = 100 - sellRatio
    const activeOrderCnt =
      classicSells.filter((r) => r.activeOrder).length + classicBuys.filter((r) => r.activeOrder).length

    return (
      <div className="flex h-full min-h-0 flex-col bg-[#121316]" data-testid="classic-grid-depth-ladder">
        <div className="flex flex-wrap items-center justify-between gap-1.5 border-b border-[#22252C] px-3 py-2">
          <div className="flex items-center gap-1.5">
            <span className="text-xs font-semibold text-emerald-300">普通網格深度</span>
            <span className="rounded bg-[#1B1D22] px-1.5 py-0.5 text-[10px] text-[#848E9C]">
              {isClassicPreview
                ? '預覽中'
                : totalShares > 0
                ? `持倉 ${totalShares} 股`
                : '掛單運作中'}
            </span>
          </div>
          <div className="flex items-center gap-1.5">
            {headerExtra}
            <span className="font-mono-num text-[10px] text-[#848E9C]">{symbol}</span>
          </div>
        </div>

        <div className="grid grid-cols-3 px-3 py-1.5 text-[10px] text-[#848E9C]">
          <span>格線價({currency})</span>
          <span className="text-right">股數 / 狀態</span>
          <span className="text-right">金額({currency})</span>
        </div>

        {/* Upper Classic Grid Sell Levels */}
        <div className="min-h-0 flex-1 space-y-0.5 overflow-y-auto px-1.5 py-1">
          <div className="px-1.5 pb-0.5 text-[10px] font-medium text-[#F23645]/90">
            ▲ 網格高賣掛單 / 賣點 ({classicSells.length})
          </div>
          {classicSells.length === 0 ? (
            <div className="px-2 py-3 text-center text-[11px] text-[#5E6673]">
              目前上方尚無持倉賣格
            </div>
          ) : (
            classicSells.map((row) => {
              const notional = row.price * row.qty
              return (
                <button
                  key={row.key}
                  type="button"
                  onClick={() => row.price > 0 && onSelectPrice?.(row.price, 'SELL')}
                  className="relative grid w-full grid-cols-3 items-center overflow-hidden rounded px-1.5 py-1 text-left font-mono-num text-[11px] transition hover:bg-[#1B1D22]"
                >
                  <div
                    className={`pointer-events-none absolute inset-y-0 right-0 ${
                      row.activeOrder ? 'bg-[#F23645]/22' : 'bg-[#F23645]/10'
                    }`}
                    style={{ width: row.activeOrder ? '72%' : '42%' }}
                  />
                  <span
                    className={`relative z-10 font-semibold ${
                      row.activeOrder ? 'text-[#FF8A93]' : 'text-[#F23645]'
                    }`}
                  >
                    {row.price.toFixed(2)}
                  </span>
                  <span className="relative z-10 text-right text-[#EAECEF]">
                    {row.qty > 0 ? `${row.qty}股 ` : ''}
                    <span
                      className={`text-[9px] ${
                        row.activeOrder ? 'font-bold text-amber-300' : 'text-[#848E9C]'
                      }`}
                    >
                      {row.tag}
                    </span>
                  </span>
                  <span className="relative z-10 text-right text-[#B7BDC6]">
                    {notional > 0 ? fmtMoney(Math.round(notional), currency, 0) : '—'}
                  </span>
                </button>
              )
            })
          )}
        </div>

        {/* Center Live Price Bar */}
        <div className="my-1 border-y border-[#22252C] bg-[#16181D] px-3 py-2">
          <div className="flex items-center justify-between">
            <div className="flex items-center gap-1">
              {hasLivePrice ? (
                <>
                  <span className={`font-mono-num text-base font-bold ${colors.pnlText(changePct)}`}>
                    {currentPrice.toFixed(2)}
                  </span>
                  {changePct >= 0 ? (
                    <ArrowUpRight className={`h-4 w-4 ${colors.upText}`} />
                  ) : (
                    <ArrowDownRight className={`h-4 w-4 ${colors.downText}`} />
                  )}
                </>
              ) : (
                <span className="font-mono-num text-base font-bold text-amber-300">—</span>
              )}
            </div>
            <span className="font-mono-num text-[11px] text-[#848E9C]">
              {!hasLivePrice ? '無即時報價' : `≈ ${fmtAltMoney(currentPrice, currency, fxRate)}`}
            </span>
          </div>
          {avgCost > 0 && !isClassicPreview && (
            <div className="mt-1 flex items-center justify-between font-mono-num text-[10px] text-sky-400">
              <span>持倉均價</span>
              <span>{fmtPrice(avgCost, currency)}</span>
            </div>
          )}
        </div>

        {/* Lower Classic Grid Buy Levels */}
        <div className="min-h-0 flex-1 space-y-0.5 overflow-y-auto px-1.5 py-1">
          <div className="px-1.5 pb-0.5 text-[10px] font-medium text-[#00B578]/90">
            ▼ 網格低買掛單 / 買點 ({classicBuys.length})
          </div>
          {classicBuys.length === 0 ? (
            <div className="px-2 py-3 text-center text-[11px] text-[#5E6673]">
              目前下方無待機低買格
            </div>
          ) : (
            classicBuys.map((row) => {
              const notional = row.price * row.qty
              return (
                <button
                  key={row.key}
                  type="button"
                  onClick={() => row.price > 0 && onSelectPrice?.(row.price, 'BUY')}
                  className="relative grid w-full grid-cols-3 items-center overflow-hidden rounded px-1.5 py-1 text-left font-mono-num text-[11px] transition hover:bg-[#1B1D22]"
                >
                  <div
                    className={`pointer-events-none absolute inset-y-0 right-0 ${
                      row.activeOrder ? 'bg-[#00B578]/22' : 'bg-[#00B578]/10'
                    }`}
                    style={{ width: row.activeOrder ? '72%' : '42%' }}
                  />
                  <span
                    className={`relative z-10 font-semibold ${
                      row.activeOrder ? 'text-emerald-300' : 'text-[#00B578]'
                    }`}
                  >
                    {row.price.toFixed(2)}
                  </span>
                  <span className="relative z-10 text-right text-[#EAECEF]">
                    {row.qty > 0 ? `${row.qty}股 ` : ''}
                    <span
                      className={`text-[9px] ${
                        row.activeOrder ? 'font-bold text-amber-300' : 'text-[#848E9C]'
                      }`}
                    >
                      {row.tag}
                    </span>
                  </span>
                  <span className="relative z-10 text-right text-[#B7BDC6]">
                    {notional > 0 ? fmtMoney(Math.round(notional), currency, 0) : '—'}
                  </span>
                </button>
              )
            })
          )}
        </div>

        {/* Bottom Classic Grid Status Strip */}
        <div className="border-t border-[#22252C] px-3 py-2">
          <div className="mb-1 flex items-center justify-between font-mono-num text-[10px]">
            <span className="text-[#00B578]">低買格 {buyRatio}%</span>
            <span className="text-[#F23645]">持倉賣格 {sellRatio}%</span>
          </div>
          <div className="flex h-1.5 w-full overflow-hidden rounded-full bg-[#1B1D22]">
            <div className="bg-[#00B578]" style={{ width: `${buyRatio}%` }} />
            <div className="bg-[#F23645]" style={{ width: `${sellRatio}%` }} />
          </div>
          <div className="mt-1.5 flex items-center justify-between text-[9px] text-[#848E9C]">
            <span>
              {isClassicPreview
                ? `預覽 ${totalGrids} 格 · 每側自動掛近 3 格`
                : `共 ${totalGrids} 格 · 套利 ${activeClassicCfg?.completed_arbitrage_count ?? 0} 次`}
            </span>
            <span className="font-mono-num text-emerald-400">
              {isClassicPreview ? '未送單' : `掛單 ${activeOrderCnt} 筆`}
            </span>
          </div>
        </div>
      </div>
    )
  }

  // Sort sell targets descending (highest price at top, matching Order Book Asks)
  const sellRows = [...tpTiers]
    .filter((t) => (t.target_price ?? 0) > 0)
    .sort((a, b) => (b.target_price ?? 0) - (a.target_price ?? 0))

  // Sort buy tranches descending (closest dip below current price first, matching Order Book Bids)
  const buyRows = [...tranches]
    .filter((t) => (t.fill_price ?? t.trigger_price) > 0)
    .sort((a, b) => (b.fill_price ?? b.trigger_price) - (a.fill_price ?? a.trigger_price))

  const maxTrancheBudget = Math.max(...buyRows.map((r) => r.allocated_usd), 1)
  const filledCount = tranches.filter((t) => t.status === 'filled').length
  const totalTranches = Math.max(tranches.length, 1)
  const filledRatio = Math.round((filledCount / totalTranches) * 100)
  const waitingRatio = 100 - filledRatio

  return (
    <div className="flex h-full flex-col bg-[#121316]">
      {/* Header matching Pionex Order Book */}
      <div className="flex flex-wrap items-center justify-between gap-1.5 border-b border-[#22252C] px-3 py-2.5">
        <div className="flex items-center gap-2">
          <span className="text-xs font-semibold text-white">寬網格深度</span>
          <span className="rounded bg-[#1B1D22] px-1.5 py-0.5 text-[10px] text-[#848E9C]">
            {isPreview ? '預覽中' : totalShares > 0 ? `持倉 ${totalShares} 股` : isTw ? '掛單中' : '待機監控'}
          </span>
        </div>
        <div className="flex items-center gap-1.5">
          {headerExtra}
          <span className="font-mono-num text-[10px] text-[#848E9C]">{symbol}</span>
        </div>
      </div>

      {/* Column Headers */}
      <div className="grid grid-cols-3 px-3 py-1.5 text-[10px] text-[#848E9C]">
        <span>{isEtf ? '目標淨值' : `目標價(${currency})`}</span>
        <span className="text-right">股數 / 批</span>
        <span className="text-right">額度({currency})</span>
      </div>

      {/* Upper Sell / Take-Profit Zone (Orange/Crimson depth bars) */}
      <div className="flex-1 space-y-0.5 px-1.5 py-1">
        <div className="px-1.5 pb-0.5 text-[10px] font-medium text-[#F96A24]/90">
          ▲ 階梯停利 / 移動停利賣點
        </div>
        {sellRows.length === 0 ? (
          <div className="px-2 py-4 text-center text-[11px] text-[#5E6673]">
            持倉或預覽寬網格後顯示停利階梯
          </div>
        ) : (
          sellRows.map((tp) => {
            const p = tp.fill_price ?? tp.target_price ?? 0
            const qty = tp.filled_shares || tp.planned_shares
            const notional = isEtf
              ? estimateEtfTierValue(tp, tpTiers, etfCostBasis, avgCost) ?? 0
              : p * qty
            const isTrailing = tp.tier === 3
            const isStaged = tp.status === 'staged'
            const isSubmitted = tp.status === 'submitted'
            // Red-team P2-23: Tier 3 protective exit in progress
            const isExiting = isTrailing && (tp.status === 'exiting' || Boolean(tp.exit_active))
            const dist =
              tp.distance_pct !== undefined
                ? tp.distance_pct
                : hasLivePrice && p > 0
                ? ((p - currentPrice) / p) * 100
                : null
            const isApproaching =
              !isStaged && !isSubmitted && tp.status === 'waiting' && dist !== null && dist > 0 && dist <= approachAlertPct
            const depthW = isTrailing ? 90 : tp.tier === 2 ? 68 : 48
            return (
              <button
                key={`sell-${tp.tier}`}
                type="button"
                onClick={() => p > 0 && onSelectPrice?.(p, 'SELL')}
                className="relative grid w-full grid-cols-3 items-center overflow-hidden rounded px-1.5 py-1.5 text-left font-mono-num text-[11px] transition hover:bg-[#1B1D22]"
              >
                <div
                  className={`pointer-events-none absolute inset-y-0 right-0 ${
                    isStaged || isSubmitted
                      ? 'bg-[#F96A24]/20'
                      : isTrailing
                      ? 'bg-purple-500/14'
                      : 'bg-[#F23645]/12'
                  }`}
                  style={{ width: `${depthW}%` }}
                />
                <span
                  className={`relative z-10 font-semibold ${
                    isStaged || isSubmitted
                      ? 'text-[#F96A24]'
                      : isTrailing
                      ? 'text-purple-400'
                      : 'text-[#F23645]'
                  }`}
                >
                  {p.toFixed(2)}
                </span>
                <span className="relative z-10 text-right text-[#EAECEF]">
                  {qty}股{' '}
                  <span
                    className={`text-[9px] ${
                      isExiting
                        ? 'font-bold text-[#FF8A93]'
                        : isSubmitted
                        ? 'font-bold text-amber-300'
                        : isStaged
                        ? 'font-bold text-[#F96A24]'
                        : isApproaching
                        ? 'font-semibold text-amber-300'
                        : 'text-[#848E9C]'
                    }`}
                  >
                    {isExiting
                      ? '出場中'
                      : isSubmitted
                      ? '委託中'
                      : isStaged
                      ? '已預掛'
                      : isApproaching
                      ? '逼近'
                      : isTrailing
                      ? '移動'
                      : `TP${tp.tier}`}
                  </span>
                </span>
                <span className="relative z-10 text-right text-[#B7BDC6]">
                  {notional > 0 ? fmtMoney(Math.round(notional), currency, 0) : '—'}
                </span>
              </button>
            )
          })
        )}
      </div>

      {/* Center Live Price Divider (Exact Pionex Order Book Mid Row) */}
      <div className="my-1 border-y border-[#22252C] bg-[#16181D] px-3 py-2">
        <div className="flex items-center justify-between">
          <div className="flex items-center gap-1">
            {hasLivePrice ? (
              <>
                <span className={`font-mono-num text-base font-bold ${colors.pnlText(changePct)}`}>
                  {currentPrice.toFixed(2)}
                </span>
                {changePct >= 0 ? (
                  <ArrowUpRight className={`h-4 w-4 ${colors.upText}`} />
                ) : (
                  <ArrowDownRight className={`h-4 w-4 ${colors.downText}`} />
                )}
              </>
            ) : (
              <span className="font-mono-num text-base font-bold text-amber-300">—</span>
            )}
          </div>
          <span className="font-mono-num text-[11px] text-[#848E9C]">
            {!hasLivePrice
              ? '無即時報價'
              : isEtf
              ? 'NAV（基期 100）'
              : `≈ ${fmtAltMoney(currentPrice, currency, fxRate)}`}
          </span>
        </div>
        {avgCost > 0 && (
          <div className="mt-1 flex items-center justify-between font-mono-num text-[10px] text-sky-400">
            <span>持倉均價</span>
            <span>{isEtf ? avgCost.toFixed(2) : fmtPrice(avgCost, currency)}</span>
          </div>
        )}
      </div>

      {/* Lower Buy / Inverted Pyramid Dip Zone (Emerald depth bars) */}
      <div className="flex-1 space-y-0.5 px-1.5 py-1">
        <div className="px-1.5 pb-0.5 text-[10px] font-medium text-[#00B578]/90">
          ▼ 倒金字塔分段抄底買點
        </div>
        {buyRows.length === 0 ? (
          <div className="px-2 py-4 text-center text-[11px] text-[#5E6673]">
            無設定買入批次
          </div>
        ) : (
          buyRows.map((tr) => {
            const p = tr.fill_price ?? tr.trigger_price
            const qty = tr.filled_shares || tr.planned_shares
            const depthW = Math.max(20, Math.round((tr.allocated_usd / maxTrancheBudget) * 100))
            const isFilled = tr.status === 'filled'
            const isStaged = tr.status === 'staged'
            const isSubmitted = tr.status === 'submitted'
            const dist =
              tr.distance_pct !== undefined
                ? tr.distance_pct
                : hasLivePrice && p > 0
                ? ((currentPrice - p) / p) * 100
                : null
            const isApproaching =
              !isFilled && !isStaged && !isSubmitted && dist !== null && dist > 0 && dist <= approachAlertPct
            return (
              <button
                key={`buy-${tr.index}`}
                type="button"
                onClick={() => p > 0 && onSelectPrice?.(p, 'BUY')}
                className="relative grid w-full grid-cols-3 items-center overflow-hidden rounded px-1.5 py-1.5 text-left font-mono-num text-[11px] transition hover:bg-[#1B1D22]"
              >
                <div
                  className={`pointer-events-none absolute inset-y-0 right-0 ${
                    isFilled
                      ? 'bg-sky-500/15'
                      : isStaged || isSubmitted
                      ? 'bg-[#F96A24]/20'
                      : 'bg-[#00B578]/14'
                  }`}
                  style={{ width: `${depthW}%` }}
                />
                <span
                  className={`relative z-10 font-semibold ${
                    isFilled
                      ? 'text-sky-400'
                      : isStaged || isSubmitted
                      ? 'text-[#F96A24]'
                      : 'text-[#00B578]'
                  }`}
                >
                  {p.toFixed(2)}
                </span>
                <span className="relative z-10 text-right text-[#EAECEF]">
                  {qty}股{' '}
                  <span
                    className={`text-[9px] ${
                      isSubmitted
                        ? 'font-bold text-amber-300'
                        : isStaged
                        ? 'font-bold text-[#F96A24]'
                        : isApproaching
                        ? 'font-semibold text-amber-300'
                        : 'text-[#848E9C]'
                    }`}
                  >
                    {isFilled
                      ? '已買'
                      : isSubmitted
                      ? '委託中'
                      : isStaged
                      ? '已預掛'
                      : isApproaching
                      ? '逼近'
                      : `B${tr.index}`}
                  </span>
                </span>
                <span className="relative z-10 text-right text-[#B7BDC6]">
                  {fmtMoney(tr.allocated_usd, currency, 0)}
                </span>
              </button>
            )
          })
        )}
      </div>

      {/* Bottom Ratio & Capital-Protection Strip */}
      <div className="border-t border-[#22252C] px-3 py-2">
        <div className="mb-1 flex items-center justify-between font-mono-num text-[10px]">
          <span className="text-[#00B578]">{isTw ? '待成交' : '待機盯盤'} {waitingRatio}%</span>
          <span className="text-sky-400">已建倉 {filledRatio}%</span>
        </div>
        <div className="flex h-1.5 w-full overflow-hidden rounded-full bg-[#1B1D22]">
          <div className="bg-[#00B578]" style={{ width: `${waitingRatio}%` }} />
          <div className="bg-sky-400" style={{ width: `${filledRatio}%` }} />
        </div>
        <div className="mt-1.5 flex items-center justify-between text-[9px] text-[#848E9C]">
          <span>
            {isEtf ? '觸及淨值才送出整籃委託' : isTw ? '買點／TP1・TP2 08:30 起直接掛 ROD（漲跌停內）' : `防卡資金：距目標 ≤${proximityStagePct}% 才送單`}
          </span>
          <span className="font-mono-num text-[#00B578]">
            掛單 {tranches.filter((t) => t.status === 'staged' || t.status === 'submitted').length + tpTiers.filter((t) => t.status === 'staged' || t.status === 'submitted').length} 筆
          </span>
        </div>
      </div>
    </div>
  )
}
