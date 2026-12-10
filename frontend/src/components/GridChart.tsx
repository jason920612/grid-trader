import { useEffect, useRef, useState } from 'react'
import {
  ColorType,
  CrosshairMode,
  LineStyle,
  createChart,
  type IChartApi,
  type ISeriesApi,
  type Time,
} from 'lightweight-charts'
import type { ColorScheme, KBar, PositionProtectionRule, TakeProfitTierState, TrancheState } from '../types'
import { getMarketColors } from '../utils/format'
import { drawClassicGridLines, drawGridLines } from '../utils/gridLines'
import { ChartDrawingLayer } from './ChartDrawingLayer'

export interface ClassicGridChartOverlay {
  gridPrices: number[]
  currentPrice: number
  perGridShares?: number
  initialBuyEnabled?: boolean
  isPreview?: boolean
  takeProfit?: number | null
  stopLoss?: number | null
  triggerPrice?: number | null
}

interface GridChartProps {
  bars: KBar[]
  /** Optional real-time price stitched in-place into today's candle without resetting zoom/scroll */
  livePrice?: number | null
  /** Active market trading date (YYYY-MM-DD); only candles matching this date are updated in-place */
  liveStitchDate?: string | null
  colorScheme: ColorScheme
  tranches?: TrancheState[]
  tpTiers?: TakeProfitTierState[]
  protectionRules?: PositionProtectionRule[]
  classicGridOverlay?: ClassicGridChartOverlay | null
  avgCost?: number
  height?: number
  /** When true (inside resizable docking layout on desktop), chart fills available vertical space via ResizeObserver */
  fillHeight?: boolean
  showLegendBar?: boolean
  loading?: boolean
  /** Compact top-left data-source badge, e.g. `免費歷史日K · 永豐即時訂閱縫合 · 2019/12/06 起` */
  sourceBadge?: string
  /** Scope key for TradingView-style persistent drawings, e.g. `US:NVDA` or `TW:2330` */
  drawingScopeKey?: string | null
  onPrefillLimitPrice?: (price: number, side: 'BUY' | 'SELL') => void
  onPrefillProtectionPrice?: (price: number) => void
}

const EMPTY_TRANCHES: TrancheState[] = []
const EMPTY_TP_TIERS: TakeProfitTierState[] = []
const EMPTY_PROTECTION_RULES: PositionProtectionRule[] = []

export function GridChart({
  bars,
  livePrice = null,
  liveStitchDate = null,
  colorScheme,
  tranches = EMPTY_TRANCHES,
  tpTiers = EMPTY_TP_TIERS,
  protectionRules = EMPTY_PROTECTION_RULES,
  classicGridOverlay = null,
  avgCost = 0,
  height = 360,
  fillHeight = false,
  showLegendBar = true,
  loading = false,
  sourceBadge,
  drawingScopeKey = null,
  onPrefillLimitPrice,
  onPrefillProtectionPrice,
}: GridChartProps) {
  const containerRef = useRef<HTMLDivElement>(null)
  const chartRef = useRef<IChartApi | null>(null)
  const seriesRef = useRef<ISeriesApi<'Candlestick'> | null>(null)
  const volumeRef = useRef<ISeriesApi<'Histogram'> | null>(null)
  const lastBarRef = useRef<KBar | null>(null)
  const [chartState, setChartState] = useState<{
    chart: IChartApi | null
    series: ISeriesApi<'Candlestick'> | null
    el: HTMLDivElement | null
  }>({ chart: null, series: null, el: null })

  useEffect(() => {
    const el = containerRef.current
    if (!el) return

    const colors = getMarketColors(colorScheme)
    const chart = createChart(el, {
      width: el.clientWidth,
      height: fillHeight && el.clientHeight > 120 ? el.clientHeight : height,
      layout: {
        background: { type: ColorType.Solid, color: '#121316' },
        textColor: '#848E9C',
        fontFamily: 'JetBrains Mono, Inter, sans-serif',
        fontSize: 11,
      },
      grid: {
        vertLines: { color: 'rgba(255, 255, 255, 0.035)' },
        horzLines: { color: 'rgba(255, 255, 255, 0.045)' },
      },
      crosshair: {
        mode: CrosshairMode.Normal,
        vertLine: { color: 'rgba(249, 106, 36, 0.45)', style: LineStyle.Dashed },
        horzLine: { color: 'rgba(249, 106, 36, 0.45)', style: LineStyle.Dashed },
      },
      rightPriceScale: {
        borderColor: '#22252C',
        scaleMargins: { top: 0.08, bottom: 0.24 },
      },
      timeScale: {
        borderColor: '#22252C',
        timeVisible: false,
        // Long ranges (3Y/5Y/全部 = 1,000+ daily bars) must fit narrow 390px screens without clipping
        minBarSpacing: 0.1,
        rightOffset: 2,
      },
      handleScroll: { mouseWheel: true, pressedMouseMove: true, horzTouchDrag: true },
      handleScale: { pinch: true, mouseWheel: true },
    })

    const candleSeries = chart.addCandlestickSeries({
      upColor: colors.upHex,
      downColor: colors.downHex,
      borderUpColor: colors.upHex,
      borderDownColor: colors.downHex,
      wickUpColor: colors.upHex,
      wickDownColor: colors.downHex,
    })

    const volumeSeries = chart.addHistogramSeries({
      priceFormat: { type: 'volume' },
      priceScaleId: '',
    })
    volumeSeries.priceScale().applyOptions({
      scaleMargins: { top: 0.8, bottom: 0 },
    })

    let disposed = false
    chartRef.current = chart
    seriesRef.current = candleSeries
    volumeRef.current = volumeSeries
    setChartState({ chart, series: candleSeries, el })

    const observer = new ResizeObserver((entries) => {
      if (disposed || !chartRef.current) return
      for (const entry of entries) {
        const w = Math.floor(entry.contentRect.width)
        const h = Math.floor(entry.contentRect.height)
        if (w > 0) {
          try {
            chart.applyOptions(h > 100 ? { width: w, height: h } : { width: w })
          } catch {
            // chart disposed during unmount
          }
        }
      }
    })
    observer.observe(el)

    return () => {
      disposed = true
      observer.disconnect()
      chartRef.current = null
      seriesRef.current = null
      volumeRef.current = null
      setChartState({ chart: null, series: null, el: null })
      try {
        chart.remove()
      } catch {
        // already removed
      }
    }
  }, [colorScheme, height])

  useEffect(() => {
    const series = seriesRef.current
    const volSeries = volumeRef.current
    const chart = chartRef.current
    if (!series || !chart) return

    const colors = getMarketColors(colorScheme)
    try {
      if (bars.length === 0) {
        // R2-P1-1: Always clear old candles when switching to a symbol with no real history!
        lastBarRef.current = null
        series.setData([])
        volSeries?.setData([])
        return
      }
      const last = bars[bars.length - 1]
      lastBarRef.current = { ...last }
      series.setData(
        bars.map((b) => ({
          time: b.time as Time,
          open: b.open,
          high: b.high,
          low: b.low,
          close: b.close,
        }))
      )
      if (volSeries) {
        volSeries.setData(
          bars.map((b) => ({
            time: b.time as Time,
            value: b.volume,
            color: b.close >= b.open ? `${colors.upHex}55` : `${colors.downHex}55`,
          }))
        )
      }
      chart.timeScale().fitContent()
    } catch {
      // ignore if chart unmounted mid-update
    }
  }, [bars, colorScheme])

  // Real-time in-place update of today's candle close/high/low without calling setData() or fitContent()
  useEffect(() => {
    const series = seriesRef.current
    const last = lastBarRef.current
    if (!series || !last || !livePrice || !Number.isFinite(livePrice) || livePrice <= 0) return
    if (liveStitchDate && last.time !== liveStitchDate) return
    const updated: KBar = {
      ...last,
      high: Math.max(last.high, livePrice),
      low: Math.min(last.low, livePrice),
      close: livePrice,
    }
    lastBarRef.current = updated
    try {
      series.update({
        time: updated.time as Time,
        open: updated.open,
        high: updated.high,
        low: updated.low,
        close: updated.close,
      })
    } catch {
      // ignore if chart disposed or bar time mismatch
    }
  }, [livePrice, liveStitchDate, colorScheme])

  useEffect(() => {
    const series = seriesRef.current
    if (!series || !chartRef.current) return

    const createdLines: ReturnType<typeof series.createPriceLine>[] = []

    try {
      createdLines.push(...drawGridLines(series, tranches, tpTiers, avgCost, LineStyle.Dashed, '持倉均價', protectionRules))
      if (classicGridOverlay && classicGridOverlay.gridPrices.length >= 2) {
        createdLines.push(
          ...drawClassicGridLines(series, classicGridOverlay.gridPrices, classicGridOverlay.currentPrice, {
            isPreview: classicGridOverlay.isPreview,
            takeProfit: classicGridOverlay.takeProfit,
            stopLoss: classicGridOverlay.stopLoss,
            triggerPrice: classicGridOverlay.triggerPrice,
          })
        )
      }
    } catch {
      // ignore if chart disposed
    }

    return () => {
      if (!chartRef.current || !seriesRef.current) return
      createdLines.forEach((line) => {
        try {
          series.removePriceLine(line)
        } catch {
          // chart may already be disposed
        }
      })
    }
  }, [tranches, tpTiers, protectionRules, classicGridOverlay, avgCost, bars])

  return (
    <div className="relative flex h-full min-h-0 w-full min-w-0 flex-col overflow-hidden bg-[#121316]">
      <div
        className={
          fillHeight
            ? 'relative h-[340px] w-full min-w-0 lg:h-auto lg:min-h-[220px] lg:flex-1'
            : 'relative min-h-[240px] w-full min-w-0 flex-1'
        }
        style={fillHeight ? undefined : { height }}
      >
        <div ref={containerRef} className="h-full w-full" />
        {drawingScopeKey && (
          <ChartDrawingLayer
            scopeKey={drawingScopeKey}
            chart={chartState.chart}
            series={chartState.series}
            containerEl={chartState.el}
            bars={bars}
            onPrefillLimitPrice={onPrefillLimitPrice}
            onPrefillProtectionPrice={onPrefillProtectionPrice}
          />
        )}
        {sourceBadge && bars.length > 0 && (
          <div className="pointer-events-none absolute left-2 top-1.5 z-10 max-w-[85%] truncate rounded bg-[#0E1013]/80 px-1.5 py-0.5 text-[10px] leading-tight text-[#848E9C]">
            {sourceBadge}
          </div>
        )}
        {loading && bars.length > 0 && (
          <div className="pointer-events-none absolute right-2 top-1.5 z-10 rounded bg-[#0E1013]/80 px-1.5 py-0.5 text-[10px] text-[#F96A24]">
            載入中…
          </div>
        )}
        {bars.length === 0 && (
          <div className="pointer-events-none absolute inset-0 flex items-center justify-center bg-[#121316]/85 px-4 text-center text-xs text-[#848E9C]">
            {loading
              ? '載入歷史 K 線資料中...'
              : '暫無歷史 K 線資料（已清除舊標的圖表以避免誤看）'}
          </div>
        )}
      </div>
      {showLegendBar && (
        <div className="flex flex-wrap items-center gap-x-4 gap-y-1 border-t border-[#22252C] bg-[#0E1013] px-3 py-1.5 text-[11px] text-[#848E9C]">
          {classicGridOverlay && classicGridOverlay.gridPrices.length >= 2 ? (
            <>
              <span className="flex items-center gap-1.5">
                <span className="inline-block h-0.5 w-3 bg-[#00B578]" />{' '}
                {classicGridOverlay.isPreview ? '預覽低買格線' : '普通網格買點'}
              </span>
              <span className="flex items-center gap-1.5">
                <span className="inline-block h-0.5 w-3 bg-[#F23645]" />{' '}
                {classicGridOverlay.isPreview ? '預覽高賣格線' : '普通網格賣點'}
              </span>
              <span className="flex items-center gap-1.5 text-[#EAECEF]">
                <span className="inline-block h-0.5 w-3 bg-[#F96A24]" />{' '}
                {classicGridOverlay.isPreview ? '普通網格預覽' : '普通網格'} ({classicGridOverlay.gridPrices.length - 1} 格)
              </span>
              {avgCost > 0 && (
                <span className="flex items-center gap-1.5">
                  <span className="inline-block h-0.5 w-3 bg-sky-400" /> 持倉均價
                </span>
              )}
              {(classicGridOverlay.takeProfit || classicGridOverlay.stopLoss) && (
                <span className="flex items-center gap-1.5">
                  <span className="inline-block h-0.5 w-3 bg-amber-400" /> 止盈 / 止損線
                </span>
              )}
            </>
          ) : (
            <>
              {tranches.length > 0 && (
                <span className="flex items-center gap-1.5">
                  <span className="inline-block h-0.5 w-3 bg-[#00B578]" /> 倒金字塔買點
                </span>
              )}
              {avgCost > 0 && (
                <span className="flex items-center gap-1.5">
                  <span className="inline-block h-0.5 w-3 bg-sky-400" /> 持倉均價
                </span>
              )}
              {tpTiers.length > 0 && (
                <>
                  <span className="flex items-center gap-1.5">
                    <span className="inline-block h-0.5 w-3 bg-[#F96A24]" /> 階梯停利線
                  </span>
                  <span className="flex items-center gap-1.5">
                    <span className="inline-block h-0.5 w-3 bg-purple-400" /> 移動停利防線
                  </span>
                </>
              )}
              {tranches.length === 0 && tpTiers.length === 0 && avgCost <= 0 && (
                <span className="text-[#5E6673]">目前無疊加策略網格線</span>
              )}
            </>
          )}
          {protectionRules.some((r) => r.status === 'active' || r.status === 'triggered') && (
            <>
              <span className="flex items-center gap-1.5">
                <span className="inline-block h-0.5 w-3 bg-[#10B981]" /> 持倉止盈
              </span>
              <span className="flex items-center gap-1.5">
                <span className="inline-block h-0.5 w-3 bg-[#F23645]" /> 持倉止損
              </span>
            </>
          )}
        </div>
      )}
    </div>
  )
}
