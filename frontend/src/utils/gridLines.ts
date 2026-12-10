import { LineStyle, type IPriceLine, type ISeriesApi } from 'lightweight-charts'
import type { PositionProtectionRule, TakeProfitTierState, TrancheState } from '../types'

/** Buy batches, average cost, take-profit, trailing-stop, and manual position protection lines. */
export function drawGridLines(
  series: ISeriesApi<'Candlestick'>,
  tranches: readonly TrancheState[],
  tpTiers: readonly TakeProfitTierState[],
  avgCost: number,
  waitingStyle: LineStyle = LineStyle.Dashed,
  avgTitle = '持倉均價',
  protectionRules: readonly PositionProtectionRule[] = []
): IPriceLine[] {
  const lines: IPriceLine[] = []
  tranches.forEach((tr) => {
    if (!tr.trigger_price || tr.trigger_price <= 0) return
    const filled = tr.status === 'filled'
    lines.push(
      series.createPriceLine({
        price: tr.fill_price ?? tr.trigger_price,
        color: filled ? '#38BDF8' : '#00B578',
        lineWidth: filled ? 1 : 2,
        lineStyle: filled ? LineStyle.Dotted : waitingStyle,
        axisLabelVisible: true,
        title: filled
          ? `已買 B${tr.index} (${tr.filled_shares}股)`
          : `買 B${tr.index} (${tr.weight_pct}%)`,
      })
    )
  })

  if (avgCost > 0) {
    lines.push(
      series.createPriceLine({
        price: avgCost,
        color: '#60A5FA',
        lineWidth: 2,
        lineStyle: LineStyle.Solid,
        axisLabelVisible: true,
        title: avgTitle,
      })
    )
  }

  tpTiers.forEach((tp) => {
    if (!tp.target_price || tp.target_price <= 0) return
    const isTrailing = tp.tier === 3
    const color = isTrailing
      ? tp.status === 'armed' || tp.status === 'exiting'
        ? '#C084FC'
        : '#9333EA'
      : tp.status === 'filled'
      ? '#64748B'
      : '#F96A24'
    lines.push(
      series.createPriceLine({
        price: tp.target_price,
        color,
        lineWidth: isTrailing && tp.status === 'armed' ? 2 : 1,
        lineStyle: isTrailing ? LineStyle.Solid : waitingStyle,
        axisLabelVisible: true,
        title: isTrailing
          ? tp.status === 'exiting'
            ? '移動停利 · 出場中'
            : tp.status === 'armed'
            ? `移動停利 (-${tp.trailing_drop_pct}%)`
            : `預備移動停利`
          : `停利 TP${tp.tier} (+${tp.target_profit_pct}%)`,
      })
    )
  })

  protectionRules.forEach((rule) => {
    if (rule.status !== 'active' && rule.status !== 'triggered') return
    const qtyTag =
      rule.qty_mode === 'shares' && rule.qty_shares
        ? `${rule.qty_shares}股`
        : rule.qty_pct != null
        ? `${rule.qty_pct}%`
        : ''
    const statusTag = rule.status === 'triggered' ? ' · 觸發中' : ''

    if (rule.kind === 'take_profit' && rule.trigger_price && rule.trigger_price > 0) {
      const pctStr =
        avgCost > 0
          ? ` (${(((rule.trigger_price - avgCost) / avgCost) * 100 >= 0 ? '+' : '') + (((rule.trigger_price - avgCost) / avgCost) * 100).toFixed(1)}%)`
          : ''
      lines.push(
        series.createPriceLine({
          price: rule.trigger_price,
          color: '#10B981',
          lineWidth: rule.status === 'triggered' ? 2 : 1,
          lineStyle: LineStyle.Dashed,
          axisLabelVisible: true,
          title: `止盈 ${rule.label}${pctStr}${qtyTag ? ` · ${qtyTag}` : ''}${statusTag}`,
        })
      )
    } else if (rule.kind === 'stop_loss' && rule.trigger_price && rule.trigger_price > 0) {
      const pctStr =
        avgCost > 0
          ? ` (${(((rule.trigger_price - avgCost) / avgCost) * 100 >= 0 ? '+' : '') + (((rule.trigger_price - avgCost) / avgCost) * 100).toFixed(1)}%)`
          : ''
      lines.push(
        series.createPriceLine({
          price: rule.trigger_price,
          color: '#F23645',
          lineWidth: rule.status === 'triggered' ? 2 : 1,
          lineStyle: LineStyle.Dashed,
          axisLabelVisible: true,
          title: `止損 ${rule.label}${pctStr}${qtyTag ? ` · ${qtyTag}` : ''}${statusTag}`,
        })
      )
    } else if (rule.kind === 'trailing_profit') {
      const linePx = rule.trailing_armed
        ? rule.trigger_price
        : rule.activation_price ?? rule.trigger_price
      if (linePx && linePx > 0) {
        lines.push(
          series.createPriceLine({
            price: linePx,
            color: rule.trailing_armed ? '#C084FC' : '#A855F7',
            lineWidth: rule.trailing_armed ? 2 : 1,
            lineStyle: rule.trailing_armed ? LineStyle.Solid : LineStyle.Dotted,
            axisLabelVisible: true,
            title: rule.trailing_armed
              ? `移動止盈 ${rule.label} (-${rule.trailing_pct ?? 0}%)${qtyTag ? ` · ${qtyTag}` : ''}${statusTag}`
              : `移動止盈啟動 ${rule.label}${qtyTag ? ` · ${qtyTag}` : ''}`,
          })
        )
      }
    } else if (rule.kind === 'trailing_stop' && rule.trigger_price && rule.trigger_price > 0) {
      lines.push(
        series.createPriceLine({
          price: rule.trigger_price,
          color: '#FB7185',
          lineWidth: 2,
          lineStyle: LineStyle.Solid,
          axisLabelVisible: true,
          title: `移動止損 ${rule.label} (-${rule.trailing_pct ?? 0}%)${qtyTag ? ` · ${qtyTag}` : ''}${statusTag}`,
        })
      )
    }
  })

  return lines
}

/** Pionex-style Classic Spot Grid overlay lines (preview or active bot). */
export function drawClassicGridLines(
  series: ISeriesApi<'Candlestick'>,
  gridPrices: readonly number[],
  currentPrice: number,
  opts: {
    isPreview?: boolean
    takeProfit?: number | null
    stopLoss?: number | null
    triggerPrice?: number | null
  } = {}
): IPriceLine[] {
  const lines: IPriceLine[] = []
  if (gridPrices.length < 2) return lines
  const lastIdx = gridPrices.length - 1
  const prefix = opts.isPreview ? '預覽 ' : ''

  gridPrices.forEach((p, idx) => {
    if (!Number.isFinite(p) || p <= 0) return
    const isBound = idx === 0 || idx === lastIdx
    const isSell = currentPrice > 0 ? p > currentPrice : idx > lastIdx / 2
    const color = isBound
      ? '#F59E0B'
      : isSell
      ? 'rgba(242, 54, 69, 0.72)'
      : 'rgba(0, 181, 120, 0.72)'
    lines.push(
      series.createPriceLine({
        price: p,
        color,
        lineWidth: isBound ? 2 : 1,
        lineStyle: isBound ? LineStyle.Solid : LineStyle.Dashed,
        axisLabelVisible: isBound || gridPrices.length <= 16,
        title:
          idx === 0
            ? `${prefix}下限`
            : idx === lastIdx
            ? `${prefix}上限`
            : gridPrices.length <= 14
            ? `${prefix}${isSell ? '賣' : '買'}#${idx}`
            : '',
      })
    )
  })

  if (opts.triggerPrice && opts.triggerPrice > 0) {
    lines.push(
      series.createPriceLine({
        price: opts.triggerPrice,
        color: '#38BDF8',
        lineWidth: 2,
        lineStyle: LineStyle.Dotted,
        axisLabelVisible: true,
        title: `${prefix}觸發價`,
      })
    )
  }
  if (opts.takeProfit && opts.takeProfit > 0) {
    lines.push(
      series.createPriceLine({
        price: opts.takeProfit,
        color: '#10B981',
        lineWidth: 2,
        lineStyle: LineStyle.Solid,
        axisLabelVisible: true,
        title: `${prefix}網格止盈`,
      })
    )
  }
  if (opts.stopLoss && opts.stopLoss > 0) {
    lines.push(
      series.createPriceLine({
        price: opts.stopLoss,
        color: '#F23645',
        lineWidth: 2,
        lineStyle: LineStyle.Solid,
        axisLabelVisible: true,
        title: `${prefix}網格止損`,
      })
    )
  }

  return lines
}
