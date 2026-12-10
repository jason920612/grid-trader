import type {
  IChartApi,
  ISeriesApi,
  ISeriesPrimitive,
  ISeriesPrimitivePaneRenderer,
  ISeriesPrimitivePaneView,
  SeriesAttachedParameter,
  Time,
} from 'lightweight-charts'
import type { ChartDrawingItem, ChartDrawingPoint, KBar } from '../types'

export const FIB_LEVELS = [0, 0.236, 0.382, 0.5, 0.618, 0.786, 1] as const
const FIB_COLORS = [
  '#94A3B8',
  '#EF4444',
  '#F59E0B',
  '#10B981',
  '#06B6D4',
  '#3B82F6',
  '#A855F7',
]

export interface DrawingRenderState {
  items: ChartDrawingItem[]
  draft: ChartDrawingItem | null
  selectedId: string | null
  hidden: boolean
  bars: KBar[]
}

export interface ScreenPoint {
  x: number
  y: number
}

export function timeToScreenX(
  chart: IChartApi,
  bars: KBar[],
  timeStr: string
): number | null {
  const ts = chart.timeScale()
  const direct = ts.timeToCoordinate(timeStr as Time)
  if (direct != null && Number.isFinite(direct)) return direct
  if (bars.length === 0) return null
  const idx = bars.findIndex((b) => b.time >= timeStr)
  if (idx >= 0) {
    const c = ts.logicalToCoordinate(idx as unknown as Parameters<typeof ts.logicalToCoordinate>[0])
    if (c != null && Number.isFinite(c)) return c
  }
  return null
}

export function screenToPoint(
  chart: IChartApi,
  series: ISeriesApi<'Candlestick'>,
  bars: KBar[],
  x: number,
  y: number,
  magnet: boolean
): ChartDrawingPoint | null {
  const rawPrice = series.coordinateToPrice(y)
  if (rawPrice == null || !Number.isFinite(rawPrice) || rawPrice <= 0) return null
  const ts = chart.timeScale()
  let timeStr = ''
  const rawTime = ts.coordinateToTime(x)
  if (typeof rawTime === 'string') {
    timeStr = rawTime
  } else {
    const logical = ts.coordinateToLogical(x)
    if (logical != null && bars.length > 0) {
      const clamped = Math.max(0, Math.min(bars.length - 1, Math.round(logical)))
      timeStr = bars[clamped].time
    }
  }
  if (!timeStr && bars.length > 0) timeStr = bars[bars.length - 1].time
  if (!timeStr) return null

  let price = Number(rawPrice)
  if (magnet && bars.length > 0) {
    const bar = bars.find((b) => b.time === timeStr)
    if (bar) {
      const candidates = [bar.open, bar.high, bar.low, bar.close]
      let best = candidates[0]
      let bestDist = Math.abs(price - best)
      for (const c of candidates) {
        const d = Math.abs(price - c)
        if (d < bestDist) {
          best = c
          bestDist = d
        }
      }
      price = best
    }
  }
  return { time: timeStr, price: Number(price.toFixed(4)) }
}

function distToSegment(px: number, py: number, x1: number, y1: number, x2: number, y2: number): number {
  const dx = x2 - x1
  const dy = y2 - y1
  const len2 = dx * dx + dy * dy
  if (len2 <= 1e-6) return Math.hypot(px - x1, py - y1)
  const t = Math.max(0, Math.min(1, ((px - x1) * dx + (py - y1) * dy) / len2))
  return Math.hypot(px - (x1 + t * dx), py - (y1 + t * dy))
}

export interface HitResult {
  id: string
  handleIndex: number | null // null = body hit
}

export function hitTestDrawings(
  chart: IChartApi,
  series: ISeriesApi<'Candlestick'>,
  bars: KBar[],
  items: ChartDrawingItem[],
  x: number,
  y: number,
  paneWidth: number
): HitResult | null {
  const handleR = 9
  const lineR = 7

  for (let i = items.length - 1; i >= 0; i--) {
    const item = items[i]
    const pts: (ScreenPoint | null)[] = item.points.map((p) => {
      const sx = timeToScreenX(chart, bars, p.time)
      const sy = series.priceToCoordinate(p.price)
      if (sy == null) return null
      return { x: sx ?? 0, y: sy }
    })

    // 1. Check anchor handles first
    for (let h = 0; h < pts.length; h++) {
      const sp = pts[h]
      if (!sp) continue
      if (item.type === 'hline') {
        // Horizontal line handle is near right-middle
        if (Math.abs(y - sp.y) <= handleR && Math.abs(x - Math.min(paneWidth - 40, Math.max(60, sp.x))) <= 14) {
          return { id: item.id, handleIndex: 0 }
        }
      } else if (Math.hypot(x - sp.x, y - sp.y) <= handleR) {
        return { id: item.id, handleIndex: h }
      }
    }

    // 2. Check shape body
    const p0 = pts[0]
    const p1 = pts[1]
    if (!p0) continue
    if (item.type === 'hline') {
      if (Math.abs(y - p0.y) <= lineR) return { id: item.id, handleIndex: null }
    } else if (item.type === 'hray') {
      if (x >= p0.x - 4 && Math.abs(y - p0.y) <= lineR) return { id: item.id, handleIndex: null }
    } else if (item.type === 'text') {
      if (x >= p0.x - 6 && x <= p0.x + 140 && y >= p0.y - 24 && y <= p0.y + 8) {
        return { id: item.id, handleIndex: null }
      }
    } else if (p1) {
      if (item.type === 'trendline') {
        if (distToSegment(x, y, p0.x, p0.y, p1.x, p1.y) <= lineR) return { id: item.id, handleIndex: null }
      } else if (item.type === 'rect' || item.type === 'measure' || item.type === 'fib') {
        const minX = Math.min(p0.x, p1.x) - 4
        const maxX = Math.max(p0.x, p1.x) + 4
        const minY = Math.min(p0.y, p1.y) - 4
        const maxY = Math.max(p0.y, p1.y) + 4
        if (x >= minX && x <= maxX && y >= minY && y <= maxY) return { id: item.id, handleIndex: null }
      } else if (item.type === 'channel') {
        if (distToSegment(x, y, p0.x, p0.y, p1.x, p1.y) <= lineR) return { id: item.id, handleIndex: null }
        const p2 = pts[2]
        if (p2) {
          const dy = p2.y - p0.y
          if (distToSegment(x, y, p0.x, p0.y + dy, p1.x, p1.y + dy) <= lineR) {
            return { id: item.id, handleIndex: null }
          }
        }
      }
    }
  }
  return null
}

function hexToRgba(hex: string, alpha: number): string {
  const clean = hex.replace('#', '')
  if (clean.length !== 6) return `rgba(249, 106, 36, ${alpha})`
  const r = parseInt(clean.slice(0, 2), 16)
  const g = parseInt(clean.slice(2, 4), 16)
  const b = parseInt(clean.slice(4, 6), 16)
  return `rgba(${r}, ${g}, ${b}, ${alpha})`
}

class ChartDrawingRenderer implements ISeriesPrimitivePaneRenderer {
  private chart: IChartApi | null = null
  private series: ISeriesApi<'Candlestick'> | null = null
  private state: DrawingRenderState

  constructor(state: DrawingRenderState) {
    this.state = state
  }

  update(chart: IChartApi | null, series: ISeriesApi<'Candlestick'> | null, state: DrawingRenderState) {
    this.chart = chart
    this.series = series
    this.state = state
  }

  draw(target: Parameters<ISeriesPrimitivePaneRenderer['draw']>[0]): void {
    const chart = this.chart
    const series = this.series
    if (!chart || !series || this.state.hidden) return

    const list = this.state.draft ? [...this.state.items, this.state.draft] : this.state.items
    if (list.length === 0) return

    target.useBitmapCoordinateSpace((scope) => {
      const ctx = scope.context
      const hpr = scope.horizontalPixelRatio
      const vpr = scope.verticalPixelRatio
      const width = scope.mediaSize.width
      const bars = this.state.bars

      ctx.save()
      ctx.scale(hpr, vpr)
      ctx.font = '11px JetBrains Mono, Inter, sans-serif'

      for (const item of list) {
        const isSelected = item.id === this.state.selectedId
        const isDraft = this.state.draft?.id === item.id
        const pts: (ScreenPoint | null)[] = item.points.map((p) => {
          const sx = timeToScreenX(chart, bars, p.time)
          const sy = series.priceToCoordinate(p.price)
          if (sy == null) return null
          return { x: sx ?? 0, y: sy }
        })
        const p0 = pts[0]
        const p1 = pts[1]
        if (!p0) continue

        ctx.strokeStyle = item.color || '#F96A24'
        ctx.lineWidth = Math.max(1, item.lineWidth || 1.5)
        ctx.setLineDash(item.dashed || isDraft ? [6, 4] : [])

        if (item.type === 'hline') {
          ctx.beginPath()
          ctx.moveTo(0, p0.y)
          ctx.lineTo(width, p0.y)
          ctx.stroke()
          // Right price pill
          const label = item.points[0].price.toFixed(2)
          ctx.setLineDash([])
          const tw = ctx.measureText(label).width + 12
          ctx.fillStyle = item.color || '#F96A24'
          ctx.fillRect(width - tw - 4, p0.y - 9, tw, 18)
          ctx.fillStyle = '#0B0C0E'
          ctx.fillText(label, width - tw + 2, p0.y + 4)
        } else if (item.type === 'hray') {
          ctx.beginPath()
          ctx.moveTo(p0.x, p0.y)
          ctx.lineTo(width, p0.y)
          ctx.stroke()
          const label = item.points[0].price.toFixed(2)
          ctx.setLineDash([])
          const tw = ctx.measureText(label).width + 12
          ctx.fillStyle = item.color || '#F96A24'
          ctx.fillRect(width - tw - 4, p0.y - 9, tw, 18)
          ctx.fillStyle = '#0B0C0E'
          ctx.fillText(label, width - tw + 2, p0.y + 4)
        } else if (item.type === 'trendline' && p1) {
          ctx.beginPath()
          ctx.moveTo(p0.x, p0.y)
          ctx.lineTo(p1.x, p1.y)
          ctx.stroke()
        } else if (item.type === 'channel' && p1) {
          ctx.beginPath()
          ctx.moveTo(p0.x, p0.y)
          ctx.lineTo(p1.x, p1.y)
          ctx.stroke()
          const p2 = pts[2]
          if (p2) {
            const dy = p2.y - p0.y
            ctx.fillStyle = hexToRgba(item.color || '#38BDF8', 0.12)
            ctx.beginPath()
            ctx.moveTo(p0.x, p0.y)
            ctx.lineTo(p1.x, p1.y)
            ctx.lineTo(p1.x, p1.y + dy)
            ctx.lineTo(p0.x, p0.y + dy)
            ctx.closePath()
            ctx.fill()

            ctx.beginPath()
            ctx.moveTo(p0.x, p0.y + dy)
            ctx.lineTo(p1.x, p1.y + dy)
            ctx.stroke()
            // Midline dashed
            ctx.save()
            ctx.setLineDash([4, 4])
            ctx.strokeStyle = hexToRgba(item.color || '#38BDF8', 0.55)
            ctx.beginPath()
            ctx.moveTo(p0.x, p0.y + dy / 2)
            ctx.lineTo(p1.x, p1.y + dy / 2)
            ctx.stroke()
            ctx.restore()
          }
        } else if (item.type === 'rect' && p1) {
          const rx = Math.min(p0.x, p1.x)
          const ry = Math.min(p0.y, p1.y)
          const rw = Math.abs(p1.x - p0.x)
          const rh = Math.abs(p1.y - p0.y)
          ctx.fillStyle = hexToRgba(item.color || '#38BDF8', 0.14)
          ctx.fillRect(rx, ry, rw, rh)
          ctx.strokeRect(rx, ry, rw, rh)
        } else if (item.type === 'fib' && p1) {
          const leftX = Math.min(p0.x, p1.x)
          const rightX = Math.max(p0.x, p1.x)
          const pr0 = item.points[0].price
          const pr1 = item.points[1].price
          const diff = pr1 - pr0
          FIB_LEVELS.forEach((lvl, li) => {
            const lvlPx = pr1 - diff * lvl
            const ly = series.priceToCoordinate(lvlPx)
            if (ly == null) return
            const col = FIB_COLORS[li % FIB_COLORS.length]
            if (li > 0) {
              const prevPx = pr1 - diff * FIB_LEVELS[li - 1]
              const prevY = series.priceToCoordinate(prevPx)
              if (prevY != null) {
                ctx.fillStyle = hexToRgba(col, 0.08)
                ctx.fillRect(leftX, Math.min(prevY, ly), Math.max(rightX - leftX, 40), Math.abs(ly - prevY))
              }
            }
            ctx.strokeStyle = col
            ctx.setLineDash(lvl === 0 || lvl === 1 ? [] : [4, 3])
            ctx.beginPath()
            ctx.moveTo(leftX, ly)
            ctx.lineTo(Math.max(rightX, leftX + 60), ly)
            ctx.stroke()
            ctx.setLineDash([])
            ctx.fillStyle = col
            ctx.fillText(`${lvl} (${lvlPx.toFixed(2)})`, leftX + 4, ly - 3)
          })
        } else if (item.type === 'measure' && p1) {
          const rx = Math.min(p0.x, p1.x)
          const ry = Math.min(p0.y, p1.y)
          const rw = Math.abs(p1.x - p0.x)
          const rh = Math.abs(p1.y - p0.y)
          const dp = item.points[1].price - item.points[0].price
          const pct = item.points[0].price > 0 ? (dp / item.points[0].price) * 100 : 0
          const isUp = dp >= 0
          const accent = isUp ? '#00B578' : '#F23645'
          ctx.fillStyle = hexToRgba(accent, 0.16)
          ctx.fillRect(rx, ry, rw, rh)
          ctx.strokeStyle = accent
          ctx.strokeRect(rx, ry, rw, rh)
          const i0 = bars.findIndex((b) => b.time === item.points[0].time)
          const i1 = bars.findIndex((b) => b.time === item.points[1].time)
          const barSpan = i0 >= 0 && i1 >= 0 ? Math.abs(i1 - i0) : 0
          const txt = `${isUp ? '+' : ''}${dp.toFixed(2)} (${isUp ? '+' : ''}${pct.toFixed(2)}%) · ${barSpan} 根K`
          ctx.setLineDash([])
          const tw = ctx.measureText(txt).width + 14
          const bx = rx + Math.max(0, (rw - tw) / 2)
          const by = isUp ? Math.max(4, ry - 22) : ry + rh + 4
          ctx.fillStyle = '#0E1013'
          ctx.fillRect(bx, by, tw, 20)
          ctx.strokeStyle = accent
          ctx.strokeRect(bx, by, tw, 20)
          ctx.fillStyle = '#EAECEF'
          ctx.fillText(txt, bx + 7, by + 14)
        } else if (item.type === 'text') {
          const txt = item.text || '註記'
          ctx.setLineDash([])
          const tw = ctx.measureText(txt).width + 14
          ctx.fillStyle = 'rgba(18, 19, 22, 0.92)'
          ctx.fillRect(p0.x, p0.y - 22, tw, 22)
          ctx.strokeStyle = item.color || '#F96A24'
          ctx.strokeRect(p0.x, p0.y - 22, tw, 22)
          ctx.fillStyle = '#EAECEF'
          ctx.fillText(txt, p0.x + 7, p0.y - 7)
        }

        // Draw handles when selected or drafting
        if (isSelected || isDraft) {
          ctx.setLineDash([])
          pts.forEach((sp) => {
            if (!sp) return
            const hx = item.type === 'hline' ? Math.min(width - 40, Math.max(60, sp.x)) : sp.x
            ctx.beginPath()
            ctx.arc(hx, sp.y, 4.5, 0, Math.PI * 2)
            ctx.fillStyle = '#0B0C0E'
            ctx.fill()
            ctx.lineWidth = 2
            ctx.strokeStyle = '#F96A24'
            ctx.stroke()
          })
        }
      }

      ctx.restore()
    })
  }
}

class ChartDrawingPaneView implements ISeriesPrimitivePaneView {
  private readonly rendererObj: ChartDrawingRenderer

  constructor(rendererObj: ChartDrawingRenderer) {
    this.rendererObj = rendererObj
  }

  zOrder(): 'top' {
    return 'top'
  }

  renderer(): ISeriesPrimitivePaneRenderer {
    return this.rendererObj
  }
}

export class ChartDrawingPrimitive implements ISeriesPrimitive<Time> {
  private chart: IChartApi | null = null
  private series: ISeriesApi<'Candlestick'> | null = null
  private requestUpdate: (() => void) | null = null
  private readonly rendererObj: ChartDrawingRenderer
  private readonly view: ChartDrawingPaneView
  private state: DrawingRenderState = {
    items: [],
    draft: null,
    selectedId: null,
    hidden: false,
    bars: [],
  }

  constructor() {
    this.rendererObj = new ChartDrawingRenderer(this.state)
    this.view = new ChartDrawingPaneView(this.rendererObj)
  }

  attached(param: SeriesAttachedParameter<Time>): void {
    this.chart = param.chart
    this.series = param.series as ISeriesApi<'Candlestick'>
    this.requestUpdate = param.requestUpdate
    this.rendererObj.update(this.chart, this.series, this.state)
  }

  detached(): void {
    this.chart = null
    this.series = null
    this.requestUpdate = null
  }

  paneViews(): readonly ISeriesPrimitivePaneView[] {
    return [this.view]
  }

  setState(next: DrawingRenderState): void {
    this.state = next
    this.rendererObj.update(this.chart, this.series, this.state)
    this.requestUpdate?.()
  }
}
