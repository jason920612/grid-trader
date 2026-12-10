import { useCallback, useEffect, useMemo, useRef, useState, type ReactNode } from 'react'
import {
  ColorType,
  CrosshairMode,
  LineStyle,
  createChart,
  type IChartApi,
  type ISeriesApi,
  type Time,
} from 'lightweight-charts'
import {
  AlertTriangle,
  BarChart3,
  RefreshCw,
} from 'lucide-react'
import { api } from '../api'
import type {
  BipartisanETFTheme,
  BrokerType,
  ColorScheme,
  CustomETFItem,
  CustomETFKBarPoint,
  CustomETFKBarStats,
  KBar,
  KBarDataSource,
  KBarRangeKey,
  TakeProfitTierState,
  TrancheState,
} from '../types'
import { fmtSignedPct, getMarketColors, isTwAccount } from '../utils/format'
import { drawGridLines } from '../utils/gridLines'
import { ChartDrawingLayer } from './ChartDrawingLayer'
import {
  DEFAULT_KBAR_RANGE,
  KBAR_RANGE_OPTIONS,
  kbarSourceBadge,
  kbarStartLabel,
  rangeStartDate,
  warmupRange,
} from '../utils/kbarRange'
import {
  isCustomEtfListFresh,
  isCustomEtfRequestable,
  useCustomEtfRequestable,
} from '../utils/liveCustomEtfs'

interface CustomETFChartMeta {
  etfId: string
  high52w: number
  low52w: number
  drawdownPct: number
  virtualNav: number
  dayChangePct: number
  navVerified: boolean
}

/** Strategy-bot grid drawn on the composite NAV chart (never on a single constituent's chart). */
export interface CustomETFGridOverlay {
  tranches: TrancheState[]
  tpTiers: TakeProfitTierState[]
  avgCost: number
  isPreview: boolean
}

interface CustomETFChartProps {
  etf?: CustomETFItem | null
  theme?: BipartisanETFTheme | null
  accountId: BrokerType
  colorScheme: ColorScheme
  height?: number
  refreshToken?: string | number
  embedded?: boolean
  onMetaLoaded?: (meta: CustomETFChartMeta) => void
  grid?: CustomETFGridOverlay | null
  toolbarExtra?: ReactNode
}

interface ChartDisplayState {
  stateKey: string
  bars: KBar[]
  ma5: CustomETFKBarPoint[]
  ma20: CustomETFKBarPoint[]
  ma60: CustomETFKBarPoint[]
  stats: CustomETFKBarStats | null
  dataSource: KBarDataSource
  /** Free-history source + live stitch source for the compact chart badge */
  historySource: string
  liveSource: string
  liveStitched: boolean
  /** Real first date shown (composite: common coverage start across constituents) */
  coverageStart: string
  limitedByListing: boolean
  navAnchored: boolean
  usesBasePrices: boolean
  baseNav: number | null
  costBasisNav: number | null
  warnings: string[]
  isComposite: boolean
  label: string
  unitPrefix: string
}

interface HoverReadout {
  time: string
  open: number
  high: number
  low: number
  close: number
  changePct: number
  volume: number
  ma5?: number
  ma20?: number
  ma60?: number
}

function computeClientSma(
  bars: KBar[],
  period: number,
  minTime: string
): CustomETFKBarPoint[] {
  if (period <= 0 || bars.length < period) return []
  const out: CustomETFKBarPoint[] = []
  let sum = 0
  for (let i = 0; i < bars.length; i++) {
    sum += bars[i].close
    if (i >= period) sum -= bars[i - period].close
    if (i >= period - 1 && (!minTime || bars[i].time >= minTime)) {
      out.push({ time: bars[i].time, value: Number((sum / period).toFixed(2)) })
    }
  }
  return out
}

function computeClientStats(displayBars: KBar[]): CustomETFKBarStats | null {
  if (displayBars.length === 0) return null
  const first = displayBars[0]
  const last = displayBars[displayBars.length - 1]
  const prevClose =
    displayBars.length >= 2 ? displayBars[displayBars.length - 2].close : first.open
  const pRet =
    first.open > 0 ? Number((((last.close - first.open) / first.open) * 100).toFixed(2)) : 0
  const lChg =
    prevClose > 0 ? Number((((last.close - prevClose) / prevClose) * 100).toFixed(2)) : 0
  let pHigh = displayBars[0].high
  let pLow = displayBars[0].low
  let peak = displayBars[0].close
  let maxDd = 0
  const rets: number[] = []
  for (let i = 0; i < displayBars.length; i++) {
    const b = displayBars[i]
    if (b.high > pHigh) pHigh = b.high
    if (b.low < pLow) pLow = b.low
    if (b.close > peak) peak = b.close
    if (peak > 0) {
      const dd = ((b.close - peak) / peak) * 100
      if (dd < maxDd) maxDd = dd
    }
    if (i > 0 && displayBars[i - 1].close > 0) {
      rets.push((b.close - displayBars[i - 1].close) / displayBars[i - 1].close)
    }
  }
  let annVol: number | null = null
  if (rets.length >= 5) {
    const mean = rets.reduce((a, r) => a + r, 0) / rets.length
    const variance =
      rets.reduce((a, r) => a + (r - mean) * (r - mean), 0) / (rets.length - 1)
    annVol = Number((Math.sqrt(Math.max(variance, 0)) * Math.sqrt(252) * 100).toFixed(2))
  }
  return {
    start_date: first.time,
    end_date: last.time,
    bar_count: displayBars.length,
    period_open: first.open,
    period_close: last.close,
    period_return_pct: pRet,
    period_high: Number(pHigh.toFixed(2)),
    period_low: Number(pLow.toFixed(2)),
    latest_change_pct: lChg,
    max_drawdown_pct: Number(maxDd.toFixed(2)),
    annualized_volatility_pct: annVol,
  }
}

function fmtCompactVol(v: number, prefix: string): string {
  if (!Number.isFinite(v) || v <= 0) return '0'
  if (v >= 1_000_000_000) return `${prefix}${(v / 1_000_000_000).toFixed(2)}B`
  if (v >= 1_000_000) return `${prefix}${(v / 1_000_000).toFixed(2)}M`
  if (v >= 1_000) return `${prefix}${(v / 1_000).toFixed(1)}K`
  return `${prefix}${Math.round(v)}`
}

export function CustomETFChart({
  etf = null,
  theme = null,
  accountId,
  colorScheme,
  height = 330,
  refreshToken,
  embedded = false,
  onMetaLoaded,
  grid = null,
  toolbarExtra,
}: CustomETFChartProps) {
  const onMetaLoadedRef = useRef(onMetaLoaded)
  onMetaLoadedRef.current = onMetaLoaded
  const colors = getMarketColors(colorScheme)
  const isTw = isTwAccount(accountId)
  const currencyPrefix = isTw ? 'NT$' : '$'
  const etfId = etf?.id ?? ''
  const themeId = theme?.id ?? ''
  const etfRequestable = useCustomEtfRequestable(accountId, etfId)
  const requestable = etfId ? etfRequestable : Boolean(themeId)
  const entityKey = etfId ? `etf:${etfId}` : themeId ? `theme:${themeId}` : ''
  const ticker = etf ? etf.ticker : theme ? theme.suggested_ticker : ''

  const constituents = useMemo(() => {
    if (etf) {
      return etf.constituents.map((c) => ({
        symbol: c.symbol,
        weight: c.target_weight_pct,
        avgCost: c.shares > 0 ? c.avg_cost : 0,
      }))
    }
    if (theme) {
      return theme.constituents.map((c) => ({
        symbol: c.symbol,
        weight: c.target_weight_pct,
        avgCost: 0,
      }))
    }
    return []
  }, [etf, theme])

  const constituentsRef = useRef(constituents)
  constituentsRef.current = constituents
  const constituentSig = constituents.map((c) => `${c.symbol}:${c.weight}`).join(',')

  const [target, setTarget] = useState<string>('ETF')
  const [range, setRange] = useState<KBarRangeKey>(DEFAULT_KBAR_RANGE)
  const [showMA, setShowMA] = useState<boolean>(true)
  const [loading, setLoading] = useState<boolean>(false)
  const [errorMsg, setErrorMsg] = useState<string>('')
  const [chartState, setChartState] = useState<ChartDisplayState | null>(null)
  const chartStateRef = useRef<ChartDisplayState | null>(null)
  chartStateRef.current = chartState
  const [hoverInfo, setHoverInfo] = useState<HoverReadout | null>(null)

  // Reset target back to composite ETF whenever switching ETF/theme
  const prevEntityRef = useRef<string>('')
  useEffect(() => {
    if (prevEntityRef.current !== entityKey) {
      prevEntityRef.current = entityKey
      setTarget('ETF')
      setHoverInfo(null)
    }
  }, [entityKey])

  // Keep constituent target valid if user edits constituent list and removes selected stock
  useEffect(() => {
    if (target !== 'ETF' && !constituents.some((c) => c.symbol === target)) {
      setTarget('ETF')
    }
  }, [constituents, target])

  const reqSeqRef = useRef(0)
  const abortRef = useRef<AbortController | null>(null)
  const visibleLoadActiveRef = useRef(false)
  const currentStateKey = `${entityKey}|${target}|${range}|${accountId ?? ''}`
  const activeChartState =
    chartState && chartState.stateKey === currentStateKey ? chartState : null

  const loadChart = useCallback(
    async (opts?: { silent?: boolean }) => {
      if (!etfId && !themeId) return
      // Checked at call time too: a timer or click may fire between a deletion and the next render
      if (etfId && !isCustomEtfRequestable(accountId, etfId)) return
      // R2-P2-2: Never let a 60s silent background refresh preempt an active visible load/retry
      // (prevents freezing `loading=true` and disabling the refresh button!).
      if (opts?.silent && visibleLoadActiveRef.current) {
        return
      }
      const seq = ++reqSeqRef.current
      abortRef.current?.abort()
      const abort = new AbortController()
      abortRef.current = abort
      const reqKey = `${entityKey}|${target}|${range}|${accountId ?? ''}`
      if (!opts?.silent) {
        visibleLoadActiveRef.current = true
        setLoading(true)
        setErrorMsg('')
      }

      try {
        if (target === 'ETF') {
          const res = etfId
            ? await api.getCustomETFKbars(etfId, 120, accountId, abort.signal, range)
            : await api.getCustomETFThemeKbars(themeId, 120, accountId, range)
          if (seq !== reqSeqRef.current) return
          setErrorMsg('')
          setChartState({
            stateKey: reqKey,
            bars: res.bars || [],
            ma5: res.ma5 || [],
            ma20: res.ma20 || [],
            ma60: res.ma60 || [],
            stats: res.stats || null,
            dataSource: res.data_source,
            historySource: res.data_source,
            liveSource: '',
            liveStitched: false,
            coverageStart: res.stats?.start_date || res.coverage_start_date || '',
            limitedByListing: Boolean(res.limited_by_listing),
            navAnchored: res.nav_anchored,
            usesBasePrices: Boolean(res.uses_base_prices ?? res.nav_anchored),
            baseNav: res.base_nav,
            costBasisNav: res.cost_basis_nav,
            warnings: res.warnings || [],
            isComposite: true,
            label: `$${res.ticker} 合成指數`,
            unitPrefix: '',
          })
          if (etfId && onMetaLoadedRef.current) {
            onMetaLoadedRef.current({
              etfId,
              high52w: Number(res.high_52w ?? res.stats?.period_high ?? 0),
              low52w: Number(res.low_52w ?? res.stats?.period_low ?? 0),
              drawdownPct: Number(res.drawdown_pct ?? 0),
              virtualNav: Number(res.virtual_nav ?? 0),
              dayChangePct: Number(res.day_change_pct ?? 0),
              navVerified: res.nav_verified !== false,
            })
          }
          if (!opts?.silent) setHoverInfo(null)
        } else {
          // Fetch a wider window so MA5/20/60 are warmed up at the first displayed bar
          const res = await api.getKBars(target, 120, accountId, warmupRange(range))
          if (seq !== reqSeqRef.current) return
          setErrorMsg('')
          const allBars = res.bars || []
          const startD = rangeStartDate(range)
          const inRange = startD ? allBars.filter((b) => b.time >= startD) : allBars
          const displayBars = inRange.length >= 2 ? inRange : allBars.slice(-2)
          const minTime = displayBars[0]?.time ?? ''
          const ma5 = computeClientSma(allBars, 5, minTime)
          const ma20 = computeClientSma(allBars, 20, minTime)
          const ma60 = computeClientSma(allBars, 60, minTime)
          const heldConstituent = constituentsRef.current.find((c) => c.symbol === target)
          // P1-1: Strictly use authoritative `res.data_source` returned by backend (NEVER infer from quote.source!)
          const mappedSource: ChartDisplayState['dataSource'] =
            displayBars.length === 0
              ? 'unavailable'
              : res.data_source || 'broker'
          setChartState({
            stateKey: reqKey,
            bars: displayBars,
            ma5,
            ma20,
            ma60,
            stats: computeClientStats(displayBars),
            dataSource: mappedSource,
            historySource: res.history?.history_source || mappedSource,
            liveSource: res.history?.live_source || '',
            liveStitched: Boolean(res.history?.live_stitched),
            coverageStart: displayBars[0]?.time ?? '',
            limitedByListing: Boolean(startD && displayBars[0] && displayBars[0].time > startD && allBars.length === inRange.length),
            navAnchored: false,
            usesBasePrices: false,
            baseNav: null,
            costBasisNav:
              heldConstituent && heldConstituent.avgCost > 0 ? heldConstituent.avgCost : null,
            warnings: [],
            isComposite: false,
            label: target,
            unitPrefix: currencyPrefix,
          })
          if (!opts?.silent) setHoverInfo(null)
        }
      } catch (err) {
        if (seq !== reqSeqRef.current) return
        if (!opts?.silent) {
          setErrorMsg((err as Error).message || '載入 K 線資料失敗，請稍後重試')
          setChartState(null)
        }
      } finally {
        // R2-P2-2: Newest completed request ALWAYS clears loading state cleanly!
        if (seq === reqSeqRef.current) {
          visibleLoadActiveRef.current = false
          setLoading(false)
        }
      }
    },
    [etfId, themeId, entityKey, constituentSig, target, range, accountId]
  )

  // Fetch when entity/target/timeframe/account/weights change; silent refresh on refreshToken updates
  const lastFetchedKeyRef = useRef<string>('')
  useEffect(() => {
    if (!requestable) return
    const isSameKey = lastFetchedKeyRef.current === currentStateKey
    lastFetchedKeyRef.current = currentStateKey
    const cur = chartStateRef.current
    loadChart({ silent: isSameKey && Boolean(cur && cur.stateKey === currentStateKey) })
  }, [loadChart, refreshToken, currentStateKey, requestable])

  // Deleted / switched away / unmounted: drop the in-flight request and ignore whatever it returns
  useEffect(() => {
    if (!requestable) return
    return () => {
      reqSeqRef.current += 1
      abortRef.current?.abort()
      abortRef.current = null
      visibleLoadActiveRef.current = false
      setLoading(false)
    }
  }, [requestable, entityKey, accountId])

  // P3-8: Gentle 60s silent background refresh while visible so live candle tracks RTH prices without resetting zoom!
  useEffect(() => {
    if (!requestable) return
    const iv = setInterval(() => {
      if (document.visibilityState === 'visible' && (!etfId || isCustomEtfListFresh())) {
        loadChart({ silent: true })
      }
    }, 60_000)
    return () => clearInterval(iv)
  }, [etfId, requestable, loadChart])

  // Lookup maps for O(1) crosshair readout (strictly bound to `activeChartState`!)
  const hoverLookupRef = useRef<Map<string, HoverReadout>>(new Map())
  const latestReadout = useMemo<HoverReadout | null>(() => {
    const map = new Map<string, HoverReadout>()
    if (!activeChartState || activeChartState.bars.length === 0) {
      hoverLookupRef.current = map
      return null
    }
    const ma5Map = new Map(activeChartState.ma5.map((p) => [p.time, p.value]))
    const ma20Map = new Map(activeChartState.ma20.map((p) => [p.time, p.value]))
    const ma60Map = new Map(activeChartState.ma60.map((p) => [p.time, p.value]))

    let lastOut: HoverReadout | null = null
    for (let i = 0; i < activeChartState.bars.length; i++) {
      const b = activeChartState.bars[i]
      const prevC = i > 0 ? activeChartState.bars[i - 1].close : b.open
      const chg = prevC > 0 ? Number((((b.close - prevC) / prevC) * 100).toFixed(2)) : 0
      const item: HoverReadout = {
        time: b.time,
        open: b.open,
        high: b.high,
        low: b.low,
        close: b.close,
        changePct: chg,
        volume: b.volume,
        ma5: ma5Map.get(b.time),
        ma20: ma20Map.get(b.time),
        ma60: ma60Map.get(b.time),
      }
      map.set(b.time, item)
      lastOut = item
    }
    hoverLookupRef.current = map
    return lastOut
  }, [activeChartState])

  // Lightweight Charts lifecycle
  const containerRef = useRef<HTMLDivElement>(null)
  const chartRef = useRef<IChartApi | null>(null)
  const candleRef = useRef<ISeriesApi<'Candlestick'> | null>(null)
  const volumeRef = useRef<ISeriesApi<'Histogram'> | null>(null)
  const ma5Ref = useRef<ISeriesApi<'Line'> | null>(null)
  const ma20Ref = useRef<ISeriesApi<'Line'> | null>(null)
  const ma60Ref = useRef<ISeriesApi<'Line'> | null>(null)
  const [drawingChartCtx, setDrawingChartCtx] = useState<{
    chart: IChartApi | null
    series: ISeriesApi<'Candlestick'> | null
    el: HTMLDivElement | null
  }>({ chart: null, series: null, el: null })

  useEffect(() => {
    const el = containerRef.current
    if (!el) return

    const chart = createChart(el, {
      width: el.clientWidth,
      height,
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
        // 3Y/5Y/全部 = 1,000+ bars must fit a 390px phone without clipping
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

    const ma5Series = chart.addLineSeries({
      color: '#F59E0B',
      lineWidth: 1,
      priceLineVisible: false,
      lastValueVisible: false,
      crosshairMarkerVisible: false,
    })
    const ma20Series = chart.addLineSeries({
      color: '#38BDF8',
      lineWidth: 1,
      priceLineVisible: false,
      lastValueVisible: false,
      crosshairMarkerVisible: false,
    })
    const ma60Series = chart.addLineSeries({
      color: '#A855F7',
      lineWidth: 1,
      priceLineVisible: false,
      lastValueVisible: false,
      crosshairMarkerVisible: false,
    })

    let disposed = false
    chartRef.current = chart
    candleRef.current = candleSeries
    volumeRef.current = volumeSeries
    ma5Ref.current = ma5Series
    ma20Ref.current = ma20Series
    ma60Ref.current = ma60Series
    setDrawingChartCtx({ chart, series: candleSeries, el })

    chart.subscribeCrosshairMove((param) => {
      if (disposed) return
      if (!param || !param.time) {
        setHoverInfo(null)
        return
      }
      let key = ''
      if (typeof param.time === 'string') {
        key = param.time
      } else if (
        typeof param.time === 'object' &&
        'year' in param.time &&
        'month' in param.time &&
        'day' in param.time
      ) {
        const bd = param.time as { year: number; month: number; day: number }
        key = `${bd.year}-${String(bd.month).padStart(2, '0')}-${String(bd.day).padStart(2, '0')}`
      }
      const found = key ? hoverLookupRef.current.get(key) : undefined
      setHoverInfo(found || null)
    })

    const observer = new ResizeObserver((entries) => {
      if (disposed || !chartRef.current) return
      for (const entry of entries) {
        const w = Math.floor(entry.contentRect.width)
        const h = Math.floor(entry.contentRect.height)
        if (w > 0) {
          try {
            chart.applyOptions(h > 100 ? { width: w, height: h } : { width: w })
          } catch {
            // chart disposed
          }
        }
      }
    })
    observer.observe(el)

    return () => {
      disposed = true
      observer.disconnect()
      chartRef.current = null
      candleRef.current = null
      volumeRef.current = null
      ma5Ref.current = null
      ma20Ref.current = null
      ma60Ref.current = null
      setDrawingChartCtx({ chart: null, series: null, el: null })
      try {
        chart.remove()
      } catch {
        // already removed
      }
    }
  }, [colors.upHex, colors.downHex, height])

  // Sync candles & volume (P2-7: clears immediately when switching ETF/target; P3-7: only fitContent on key change!)
  const lastFittedKeyRef = useRef<string>('')
  useEffect(() => {
    const candle = candleRef.current
    const vol = volumeRef.current
    const chart = chartRef.current
    if (!candle || !chart) return

    const bars = activeChartState?.bars ?? []
    try {
      if (bars.length === 0) {
        candle.setData([])
        vol?.setData([])
        lastFittedKeyRef.current = ''
        return
      }
      candle.setData(
        bars.map((b) => ({
          time: b.time as Time,
          open: b.open,
          high: b.high,
          low: b.low,
          close: b.close,
        }))
      )
      vol?.setData(
        bars.map((b) => ({
          time: b.time as Time,
          value: b.volume,
          color: b.close >= b.open ? `${colors.upHex}55` : `${colors.downHex}55`,
        }))
      )
      const fitKey = `${activeChartState?.stateKey ?? ''}|${colors.upHex}|${height}`
      if (lastFittedKeyRef.current !== fitKey) {
        lastFittedKeyRef.current = fitKey
        chart.timeScale().fitContent()
      }
    } catch {
      // ignore mid-unmount update
    }
  }, [activeChartState, colors.upHex, colors.downHex, height])

  // P3-7: Separate MA overlay effect so toggling MA NEVER resets user zoom/pan!
  useEffect(() => {
    const m5 = ma5Ref.current
    const m20 = ma20Ref.current
    const m60 = ma60Ref.current
    if (!chartRef.current) return
    try {
      if (showMA && activeChartState && activeChartState.bars.length > 0) {
        m5?.setData(activeChartState.ma5.map((p) => ({ time: p.time as Time, value: p.value })))
        m20?.setData(activeChartState.ma20.map((p) => ({ time: p.time as Time, value: p.value })))
        m60?.setData(activeChartState.ma60.map((p) => ({ time: p.time as Time, value: p.value })))
      } else {
        m5?.setData([])
        m20?.setData([])
        m60?.setData([])
      }
    } catch {
      // ignore mid-unmount update
    }
  }, [activeChartState, showMA, colors.upHex, colors.downHex, height])

  // Reference horizontal lines (P3-7: re-attach cleanly when colorScheme or height recreates the chart!)
  useEffect(() => {
    const candle = candleRef.current
    if (!candle || !chartRef.current || !activeChartState || activeChartState.bars.length === 0) return

    const lines: ReturnType<typeof candle.createPriceLine>[] = []
    try {
      if (activeChartState.isComposite && activeChartState.baseNav && activeChartState.baseNav > 0) {
        const linePrice = activeChartState.usesBasePrices ? activeChartState.baseNav : 100
        lines.push(
          candle.createPriceLine({
            price: linePrice,
            color: '#64748B',
            lineWidth: 1,
            lineStyle: LineStyle.Dashed,
            axisLabelVisible: true,
            title: activeChartState.usesBasePrices
              ? `基準 NAV ${activeChartState.baseNav.toFixed(2)}`
              : '起點 100',
          })
        )
      }
      if (activeChartState.costBasisNav && activeChartState.costBasisNav > 0) {
        lines.push(
          candle.createPriceLine({
            price: activeChartState.costBasisNav,
            color: '#60A5FA',
            lineWidth: 2,
            lineStyle: LineStyle.Solid,
            axisLabelVisible: true,
            title: activeChartState.isComposite ? '持倉成本等價 NAV' : '持倉均價',
          })
        )
      }
    } catch {
      // ignore if disposed
    }

    return () => {
      if (!chartRef.current || !candleRef.current) return
      lines.forEach((ln) => {
        try {
          candle.removePriceLine(ln)
        } catch {
          // already disposed
        }
      })
    }
  }, [activeChartState, colors.upHex, colors.downHex, height])

  // Strategy-bot grid lines: dashed while previewing a form, solid for a running bot
  useEffect(() => {
    const candle = candleRef.current
    if (!candle || !chartRef.current || !grid) return
    if (!activeChartState?.isComposite || activeChartState.bars.length === 0) return
    let lines: ReturnType<typeof drawGridLines> = []
    try {
      lines = drawGridLines(
        candle,
        grid.tranches,
        grid.tpTiers,
        grid.avgCost,
        grid.isPreview ? LineStyle.Dashed : LineStyle.Solid,
        grid.isPreview ? '預估均價' : '機器人均價'
      )
    } catch {
      // ignore if disposed
    }
    return () => {
      if (!chartRef.current || !candleRef.current) return
      lines.forEach((ln) => {
        try {
          candle.removePriceLine(ln)
        } catch {
          // already disposed
        }
      })
    }
  }, [grid, activeChartState, colors.upHex, colors.downHex, height])

  const activeReadout = activeChartState ? (hoverInfo ?? latestReadout) : null
  const stats = activeChartState?.stats ?? null
  const isComposite = activeChartState?.isComposite ?? target === 'ETF'
  const prefix = activeChartState?.unitPrefix ?? ''

  const sourceBadge = () => {
    const src = activeChartState?.dataSource
    if (!src) return null
    if (src === 'yahoo' || src === 'finmind' || src === 'stooq') {
      const startLbl = kbarStartLabel(activeChartState?.coverageStart)
      const label = kbarSourceBadge(src, {
        history_source: activeChartState?.historySource || src,
        live_source: activeChartState?.liveSource || '',
        live_stitched: Boolean(activeChartState?.liveStitched),
      })
      return (
        <span
          className="max-w-full truncate rounded bg-[#00B578]/15 px-1.5 py-0.5 text-[10px] font-semibold text-[#00B578]"
          title={
            activeChartState?.limitedByListing
              ? '受較晚掛牌成分股限制，僅顯示所有成分股的共同有效區間'
              : undefined
          }
        >
          {label}
          {startLbl && (
            <span className={activeChartState?.limitedByListing ? 'text-amber-300' : 'font-normal opacity-80'}>
              {' · '}
              {activeChartState?.isComposite && activeChartState?.limitedByListing ? '共同起始 ' : ''}
              {startLbl}
            </span>
          )}
        </span>
      )
    }
    if (src === 'simulated') {
      return (
        <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
          離線模擬 K 線
        </span>
      )
    }
    if (src === 'unavailable') {
      return (
        <span className="rounded bg-[#F23645]/20 px-1.5 py-0.5 text-[10px] font-semibold text-[#FF8A93]">
          暫無歷史 K 線
        </span>
      )
    }
    return (
      <span className="rounded bg-sky-500/15 px-1.5 py-0.5 text-[10px] font-semibold text-sky-300">
        券商歷史日K
      </span>
    )
  }

  return (
    <div
      className={
        embedded
          ? 'overflow-hidden bg-[#121316]'
          : 'overflow-hidden rounded-xl border border-[#22252C] bg-[#121316]'
      }
    >
      {/* Toolbar Row 1: Title + Timeframes + MA Toggle + Refresh */}
      <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#22252C] px-3.5 py-2">
        <div className="flex flex-wrap items-center gap-2">
          <div className="flex items-center gap-1.5 text-xs font-bold text-white">
            <BarChart3 className="h-4 w-4 text-[#F96A24]" />
            <span>
              {target === 'ETF' ? `$${ticker} 合成指數 K 線圖` : `${target} 成分股 K 線圖`}
            </span>
          </div>
          {sourceBadge()}
          {loading && (
            <span className="inline-flex items-center gap-1 text-[11px] text-[#848E9C]">
              <RefreshCw className="h-3 w-3 animate-spin" /> 載入中
            </span>
          )}
        </div>

        <div className="flex flex-wrap items-center gap-1.5 text-[11px]">
          {toolbarExtra}
          <div className="flex items-center rounded-md border border-[#22252C] bg-[#0E1013] p-0.5">
            {KBAR_RANGE_OPTIONS.map((opt) => (
              <button
                key={opt.key}
                type="button"
                onClick={() => setRange(opt.key)}
                className={`rounded px-1.5 py-0.5 font-medium transition sm:px-2 ${
                  range === opt.key
                    ? 'bg-[#22252C] text-[#F96A24]'
                    : 'text-[#848E9C] hover:text-white'
                }`}
              >
                {opt.label}
              </button>
            ))}
          </div>

          <button
            type="button"
            onClick={() => setShowMA((v) => !v)}
            className={`rounded-md border px-2 py-0.5 font-mono-num text-[10px] font-semibold transition ${
              showMA
                ? 'border-[#F59E0B]/50 bg-[#F59E0B]/10 text-[#F59E0B]'
                : 'border-[#22252C] bg-[#0E1013] text-[#848E9C] hover:text-white'
            }`}
          >
            均線 MA
          </button>

          <button
            type="button"
            disabled={loading}
            onClick={() => loadChart()}
            title="重新載入 K 線"
            className="inline-flex items-center gap-1 rounded-md border border-[#22252C] bg-[#0E1013] px-2 py-0.5 text-[10px] text-[#B7BDC6] hover:border-[#F96A24] hover:text-white disabled:opacity-40"
          >
            <RefreshCw className={`h-3 w-3 ${loading ? 'animate-spin' : ''}`} />
          </button>
        </div>
      </div>

      {/* Toolbar Row 2: Composite ETF vs Constituent Switcher Pills */}
      <div className="flex items-center gap-1.5 overflow-x-auto border-b border-[#1D2027] bg-[#0E1013] px-3.5 py-1.5 text-[11px]">
        <button
          type="button"
          onClick={() => setTarget('ETF')}
          className={`shrink-0 rounded-md border px-2.5 py-1 font-mono-num font-bold transition ${
            target === 'ETF'
              ? 'border-[#F96A24] bg-[#F96A24]/15 text-[#F96A24]'
              : 'border-[#22252C] bg-[#15171C] text-[#B7BDC6] hover:border-[#3A3F4B] hover:text-white'
          }`}
        >
          ${ticker} 合成指數
        </button>
        {constituents.map((c) => {
          const active = target === c.symbol
          return (
            <button
              key={c.symbol}
              type="button"
              onClick={() => setTarget(c.symbol)}
              className={`shrink-0 rounded-md border px-2 py-1 font-mono-num transition ${
                active
                  ? 'border-[#38BDF8] bg-[#38BDF8]/15 font-bold text-[#38BDF8]'
                  : 'border-[#22252C] bg-[#15171C] text-[#848E9C] hover:border-[#3A3F4B] hover:text-white'
              }`}
            >
              {c.symbol}{' '}
              <span className="text-[10px] opacity-75">{c.weight}%</span>
            </button>
          )
        })}
      </div>

      {/* Interactive Crosshair OHLCV + MA Readout Strip */}
      {activeReadout && (
        <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#1D2027] bg-[#101216] px-3.5 py-1.5 font-mono-num text-[11px]">
          <div className="flex flex-wrap items-center gap-x-3 gap-y-0.5 text-[#B7BDC6]">
            <span className="font-semibold text-white">{activeReadout.time}</span>
            <span>
              開 <b className="text-white">{prefix}{activeReadout.open.toFixed(2)}</b>
            </span>
            <span>
              高 <b className="text-white">{prefix}{activeReadout.high.toFixed(2)}</b>
            </span>
            <span>
              低 <b className="text-white">{prefix}{activeReadout.low.toFixed(2)}</b>
            </span>
            <span>
              收{' '}
              <b className={colors.pnlText(activeReadout.changePct)}>
                {prefix}{activeReadout.close.toFixed(2)} ({fmtSignedPct(activeReadout.changePct)})
              </b>
            </span>
            <span className="text-[#848E9C]">
              {isComposite ? '加權額' : '量'} {fmtCompactVol(activeReadout.volume, isComposite ? currencyPrefix : '')}
            </span>
          </div>

          {showMA && (
            <div className="flex flex-wrap items-center gap-x-2.5 text-[10px]">
              {activeReadout.ma5 !== undefined && (
                <span className="text-[#F59E0B]">MA5 {activeReadout.ma5.toFixed(2)}</span>
              )}
              {activeReadout.ma20 !== undefined && (
                <span className="text-[#38BDF8]">MA20 {activeReadout.ma20.toFixed(2)}</span>
              )}
              {activeReadout.ma60 !== undefined && (
                <span className="text-[#A855F7]">MA60 {activeReadout.ma60.toFixed(2)}</span>
              )}
            </div>
          )}
        </div>
      )}

      {/* Warnings (e.g., partial constituent coverage or IPO truncation) */}
      {activeChartState && activeChartState.warnings.length > 0 && (
        <div className="space-y-1 border-b border-amber-500/25 bg-amber-950/25 px-3.5 py-1.5 text-[11px] text-amber-200">
          {activeChartState.warnings.map((w, idx) => (
            <div key={idx} className="flex items-start gap-1.5">
              <AlertTriangle className="mt-0.5 h-3.5 w-3.5 shrink-0 text-amber-400" />
              <span>{w}</span>
            </div>
          ))}
        </div>
      )}

      {/* Main Chart Canvas + Loading / Error / Empty Overlays */}
      <div className="relative w-full bg-[#121316]" style={{ height }}>
        <div ref={containerRef} className="h-full w-full" />
        <ChartDrawingLayer
          scopeKey={
            target === 'ETF'
              ? etf
                ? `ETF:${etf.id}`
                : theme
                ? `THEME:${theme.id}`
                : null
              : `${isTwAccount(accountId) ? 'TW' : 'US'}:${target}`
          }
          chart={drawingChartCtx.chart}
          series={drawingChartCtx.series}
          containerEl={drawingChartCtx.el}
          bars={activeChartState?.bars ?? []}
        />

        {loading && !activeChartState && !errorMsg && (
          <div className="absolute inset-0 flex flex-col items-center justify-center gap-2 bg-[#121316]/85 text-xs text-[#848E9C]">
            <RefreshCw className="h-5 w-5 animate-spin text-[#F96A24]" />
            <span>正在載入 {target === 'ETF' ? `$${ticker} 合成` : target} K 線資料...</span>
          </div>
        )}

        {(errorMsg || (!loading && activeChartState && activeChartState.bars.length === 0)) && (
          <div className="absolute inset-0 flex flex-col items-center justify-center gap-2.5 bg-[#121316]/90 px-4 text-center">
            <AlertTriangle className="h-6 w-6 text-amber-400" />
            <div className="text-xs font-semibold text-[#EAECEF]">
              {errorMsg || '目前暫無可用的歷史 K 線資料'}
            </div>
            <button
              type="button"
              onClick={() => loadChart()}
              className="inline-flex items-center gap-1.5 rounded-lg bg-[#F96A24] px-3 py-1.5 text-xs font-bold text-white hover:bg-[#FF7A38]"
            >
              <RefreshCw className="h-3.5 w-3.5" /> 重新載入 K 線
            </button>
          </div>
        )}
      </div>

      {/* Bottom Period Performance & Risk Summary Bar */}
      <div className="flex flex-wrap items-center justify-between gap-2 border-t border-[#22252C] bg-[#0E1013] px-3.5 py-2 text-[11px]">
        {stats ? (
          <div className="flex flex-wrap items-center gap-x-4 gap-y-1 font-mono-num">
            <span className="text-[#848E9C]">
              區間漲跌{' '}
              <b className={colors.pnlText(stats.period_return_pct)}>
                {fmtSignedPct(stats.period_return_pct)}
              </b>
            </span>
            <span className="text-[#848E9C]">
              區間高/低{' '}
              <b className="text-white">
                {prefix}{stats.period_high.toFixed(2)} / {prefix}{stats.period_low.toFixed(2)}
              </b>
            </span>
            <span className="text-[#848E9C]">
              最大回撤(收盤){' '}
              <b className="text-[#FF7882]">{stats.max_drawdown_pct.toFixed(2)}%</b>
            </span>
            {stats.annualized_volatility_pct !== null && (
              <span className="text-[#848E9C]">
                年化波動 <b className="text-white">{stats.annualized_volatility_pct.toFixed(1)}%</b>
              </span>
            )}
          </div>
        ) : (
          <span className="text-[#5E6673]">—</span>
        )}

        <span className="text-[10px] text-[#5E6673]">
          {isComposite
            ? '依現行目標權重加權合成（成立／調整權重前為回溯估值；日高／日低為成分股包絡區間）'
            : '單一成分股歷史日 K（可滾輪縮放、拖曳與十字線查價）'}
        </span>
      </div>
    </div>
  )
}
