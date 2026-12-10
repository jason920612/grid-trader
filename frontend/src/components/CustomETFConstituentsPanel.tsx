import { Edit3, PieChart } from 'lucide-react'
import type { ColorScheme, CurrencyType, CustomETFItem } from '../types'
import {
  fmtAltMoney,
  fmtMoney,
  fmtPrice,
  fmtSignedMoney,
  fmtSignedPct,
  getMarketColors,
} from '../utils/format'

interface CustomETFConstituentsPanelProps {
  etf: CustomETFItem
  currency: CurrencyType
  fxRate: number
  colorScheme: ColorScheme
  isPaperAccount: boolean
  onSelectConstituentStock: (symbol: string) => void
  onManageEtf?: (etfId: string) => void
}

/**
 * Middle-column depth panel for Custom ETFs in TradingTerminalView.
 * Styled to match GridDepthLadder's dark Pionex order-book aesthetic, showing
 * live NAV anchor, target vs actual constituent weights, live constituent prices,
 * and one-click jump to inspect/trade any underlying constituent stock.
 */
export function CustomETFConstituentsPanel({
  etf,
  currency,
  fxRate,
  colorScheme,
  isPaperAccount,
  onSelectConstituentStock,
  onManageEtf,
}: CustomETFConstituentsPanelProps) {
  const colors = getMarketColors(colorScheme)
  const navVerified = etf.nav_verified !== false
  const navReady = isPaperAccount || navVerified

  const sortedConstituents = [...etf.constituents].sort(
    (a, b) => b.target_weight_pct - a.target_weight_pct
  )

  return (
    <div className="flex h-full flex-col bg-[#121316]">
      {/* Header matching GridDepthLadder */}
      <div className="flex items-center justify-between border-b border-[#22252C] px-3 py-2">
        <span className="flex items-center gap-1.5 text-xs font-bold text-white">
          <PieChart className="h-3.5 w-3.5 text-violet-400" />
          成分股權重深度
        </span>
        <span className="font-mono-num text-[10px] text-[#848E9C]">
          {etf.constituents.length} 檔 · 偏離 {etf.max_abs_drift_pct.toFixed(1)}%
        </span>
      </div>

      {/* Center NAV Anchor Banner */}
      <div className="border-b border-[#22252C] bg-[#0E1013] px-3 py-2.5">
        <div className="flex items-baseline justify-between">
          <div>
            <div className="flex items-center gap-1 text-[10px] text-[#848E9C]">
              <span>虛擬淨值 NAV（基期 100）</span>
              {!navVerified && (
                <span
                  title={etf.nav_unverified_reason || '淨值尚未通過報價或拆合股驗證'}
                  className="rounded bg-amber-500/20 px-1 py-0.5 text-[9px] font-bold text-amber-300"
                >
                  未驗證
                </span>
              )}
            </div>
            <div
              className={`font-mono-num text-lg font-bold leading-tight ${
                navReady && navVerified ? colors.pnlText(etf.day_change_pct) : 'text-amber-300'
              }`}
            >
              {navReady ? etf.virtual_nav.toFixed(2) : '—'}
            </div>
          </div>
          <div className="text-right font-mono-num">
            <div
              className={`text-xs font-bold ${
                navReady && navVerified ? colors.pnlText(etf.day_change_pct) : 'text-amber-300'
              }`}
            >
              {navReady && navVerified ? fmtSignedPct(etf.day_change_pct) : '待驗證'}
            </div>
            <div className="text-[10px] text-[#848E9C]">
              累計 {navReady && navVerified ? fmtSignedPct(etf.nav_return_pct) : '—'}
            </div>
          </div>
        </div>
        {etf.total_shares > 0 && (
          <div className="mt-2 flex items-center justify-between border-t border-[#1D2027] pt-1.5 font-mono-num text-[10px]">
            <span className="text-[#848E9C]">
              市值 {fmtMoney(etf.market_value_usd, currency, 0)}
            </span>
            <span className={`font-semibold ${colors.pnlText(etf.unrealized_pnl_usd)}`}>
              {fmtSignedMoney(etf.unrealized_pnl_usd, currency)} ({fmtSignedPct(etf.unrealized_pnl_pct)})
            </span>
          </div>
        )}
      </div>

      {/* Column headers */}
      <div className="grid grid-cols-12 border-b border-[#1D2027] px-3 py-1.5 text-[10px] text-[#848E9C]">
        <span className="col-span-5">成分股 / 持股</span>
        <span className="col-span-4 text-right">現價 / 漲跌</span>
        <span className="col-span-3 text-right">權重</span>
      </div>

      {/* Scrollable Constituent Rows (click to jump directly to that stock!) */}
      <div className="flex-1 divide-y divide-[#1A1D24] overflow-y-auto">
        {sortedConstituents.map((c) => {
          const barW = Math.min(Math.max(c.actual_weight_pct > 0 ? c.actual_weight_pct : c.target_weight_pct, 2), 100)
          const driftAbs = Math.abs(c.drift_pct)
          return (
            <button
              key={c.symbol}
              type="button"
              onClick={() => onSelectConstituentStock(c.symbol)}
              className="relative grid w-full grid-cols-12 items-center px-3 py-2 text-left transition hover:bg-[#1B1D22]"
              title={`點擊切換查看 ${c.symbol} 個股 K 線與下單`}
            >
              {/* Subtle depth bar behind row */}
              <span
                className="pointer-events-none absolute inset-y-0 right-0 bg-violet-500/8"
                style={{ width: `${barW}%` }}
              />
              <div className="relative col-span-5 min-w-0 pr-1">
                <div className="truncate font-mono-num text-xs font-bold text-white">
                  {c.symbol}
                </div>
                <div className="truncate text-[10px] text-[#848E9C]">
                  {c.shares > 0
                    ? `${c.shares.toLocaleString()} 股`
                    : c.name_zh || c.role || '未持倉'}
                </div>
              </div>
              <div className="relative col-span-4 text-right font-mono-num">
                <div className="text-[11px] font-semibold text-[#EAECEF]">
                  {c.current_price != null ? fmtPrice(c.current_price, currency) : '—'}
                </div>
                <div
                  className={`text-[10px] ${
                    c.change_pct == null
                      ? 'text-amber-300'
                      : colors.pnlText(c.change_pct)
                  }`}
                >
                  {c.change_pct != null ? fmtSignedPct(c.change_pct, 1) : '無報價'}
                </div>
              </div>
              <div className="relative col-span-3 text-right font-mono-num">
                <div className="text-[11px] font-bold text-white">
                  {c.target_weight_pct.toFixed(0)}%
                </div>
                {etf.market_value_usd > 0 ? (
                  <div
                    className={`text-[10px] ${
                      driftAbs >= 5 ? 'font-semibold text-amber-300' : 'text-[#848E9C]'
                    }`}
                  >
                    實 {c.actual_weight_pct.toFixed(0)}%
                  </div>
                ) : (
                  <div className="text-[10px] text-[#5E6673]">目標</div>
                )}
              </div>
            </button>
          )
        })}
      </div>

      {/* Footer info + Manage button */}
      <div className="border-t border-[#22252C] bg-[#0E1013] px-3 py-2 text-[10px]">
        {etf.market_value_usd > 0 && (
          <div className="mb-1.5 flex items-center justify-between font-mono-num text-[#848E9C]">
            <span>折算約當</span>
            <span>≈ {fmtAltMoney(etf.market_value_usd, currency, fxRate)}</span>
          </div>
        )}
        {onManageEtf ? (
          <button
            type="button"
            onClick={() => onManageEtf(etf.id)}
            className="flex w-full items-center justify-center gap-1 rounded-md border border-[#2B2F36] bg-[#16181D] py-1.5 text-[11px] font-semibold text-[#EAECEF] hover:border-violet-400/60 hover:text-white"
          >
            <Edit3 className="h-3 w-3 text-violet-400" />
            編輯成分股 / 權重設定
          </button>
        ) : (
          <div className="text-center text-[#5E6673]">點擊任一成分股切換個股 K 線</div>
        )}
      </div>
    </div>
  )
}
