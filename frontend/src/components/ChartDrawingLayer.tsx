import { useCallback, useEffect, useRef, useState } from 'react'
import {
  ArrowRight,
  Crosshair,
  Eye,
  EyeOff,
  GitCommitHorizontal,
  Magnet,
  Minus,
  MousePointer2,
  Redo2,
  Ruler,
  SlidersHorizontal,
  Square,
  Trash2,
  TrendingUp,
  Type,
  Undo2,
} from 'lucide-react'
import type { IChartApi, ISeriesApi } from 'lightweight-charts'
import { api } from '../api'
import type { ChartDrawingItem, ChartDrawingPoint, ChartDrawingTool, KBar } from '../types'
import {
  ChartDrawingPrimitive,
  hitTestDrawings,
  screenToPoint,
  timeToScreenX,
} from './chartDrawingPrimitive'

const STORAGE_PREFIX = 'gt_chart_drawings_v1:'
const COLOR_PRESETS = ['#F96A24', '#38BDF8', '#00B578', '#F23645', '#A855F7', '#FACC15', '#EAECEF']

interface ChartDrawingControllerProps {
  scopeKey?: string | null
  chart: IChartApi | null
  series: ISeriesApi<'Candlestick'> | null
  containerEl: HTMLDivElement | null
  bars: KBar[]
  onPrefillLimitPrice?: (price: number, side: 'BUY' | 'SELL') => void
  onPrefillProtectionPrice?: (price: number) => void
}

function requiredPoints(tool: Exclude<ChartDrawingTool, 'cursor'>): number {
  if (tool === 'hline' || tool === 'hray' || tool === 'text') return 1
  if (tool === 'channel') return 3
  return 2
}

function makeId(): string {
  return `drw-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 7)}`
}

export function ChartDrawingLayer({
  scopeKey,
  chart,
  series,
  containerEl,
  bars,
  onPrefillLimitPrice,
  onPrefillProtectionPrice,
}: ChartDrawingControllerProps) {
  const [tool, setTool] = useState<ChartDrawingTool>('cursor')
  const [magnet, setMagnet] = useState(true)
  const [hidden, setHidden] = useState(false)
  const [items, setItems] = useState<ChartDrawingItem[]>([])
  const [draft, setDraft] = useState<ChartDrawingItem | null>(null)
  const [selectedId, setSelectedId] = useState<string | null>(null)
  const [activeColor, setActiveColor] = useState('#F96A24')
  const [activeWidth, setActiveWidth] = useState(2)
  const [activeDashed, setActiveDashed] = useState(false)
  const [history, setHistory] = useState<ChartDrawingItem[][]>([])
  const [future, setFuture] = useState<ChartDrawingItem[][]>([])
  const [textModal, setTextModal] = useState<{ pt: ChartDrawingPoint; value: string } | null>(null)

  const primitiveRef = useRef<ChartDrawingPrimitive | null>(null)
  const saveTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null)
  const dragRef = useRef<{
    id: string
    handleIndex: number | null
    startX: number
    startY: number
    origPoints: ChartDrawingPoint[]
    origSnapshot: ChartDrawingItem[]
    moved: boolean
  } | null>(null)
  const itemsRef = useRef(items)
  itemsRef.current = items
  const draftRef = useRef(draft)
  draftRef.current = draft
  const barsRef = useRef(bars)
  barsRef.current = bars

  // Attach/detach native ISeriesPrimitive on the candlestick series
  useEffect(() => {
    if (!series) return
    const prim = new ChartDrawingPrimitive()
    primitiveRef.current = prim
    try {
      series.attachPrimitive(prim)
    } catch {
      // ignore if series disposed
    }
    return () => {
      try {
        series.detachPrimitive(prim)
      } catch {
        // already detached
      }
      if (primitiveRef.current === prim) primitiveRef.current = null
    }
  }, [series])

  // Sync render state to primitive
  useEffect(() => {
    primitiveRef.current?.setState({ items, draft, selectedId, hidden, bars })
  }, [items, draft, selectedId, hidden, bars])

  // Load persisted drawings when scopeKey changes
  useEffect(() => {
    setDraft(null)
    setSelectedId(null)
    setHistory([])
    setFuture([])
    if (!scopeKey) {
      setItems([])
      return
    }
    let cancelled = false
    try {
      const localRaw = localStorage.getItem(STORAGE_PREFIX + scopeKey)
      if (localRaw) {
        const parsed = JSON.parse(localRaw)
        if (Array.isArray(parsed)) setItems(parsed)
      } else {
        setItems([])
      }
    } catch {
      setItems([])
    }
    api
      .getChartDrawings(scopeKey)
      .then((res) => {
        if (!cancelled && Array.isArray(res.items)) {
          setItems(res.items)
          try {
            localStorage.setItem(STORAGE_PREFIX + scopeKey, JSON.stringify(res.items))
          } catch {
            // ignore quota errors
          }
        }
      })
      .catch(() => {
        // localStorage fallback already loaded
      })
    return () => {
      cancelled = true
    }
  }, [scopeKey])

  const persistItems = useCallback(
    (next: ChartDrawingItem[]) => {
      if (!scopeKey) return
      try {
        localStorage.setItem(STORAGE_PREFIX + scopeKey, JSON.stringify(next))
      } catch {
        // ignore quota errors
      }
      if (saveTimerRef.current) clearTimeout(saveTimerRef.current)
      saveTimerRef.current = setTimeout(() => {
        api.saveChartDrawings(scopeKey, next).catch(() => {
          // keep local copy
        })
      }, 350)
    },
    [scopeKey]
  )

  const commitItems = useCallback(
    (next: ChartDrawingItem[], prevOverride?: ChartDrawingItem[]) => {
      setHistory((h) => [...h.slice(-29), prevOverride ?? itemsRef.current])
      setFuture([])
      setItems(next)
      persistItems(next)
    },
    [persistItems]
  )

  const undo = useCallback(() => {
    setHistory((h) => {
      if (h.length === 0) return h
      const prev = h[h.length - 1]
      setFuture((f) => [itemsRef.current, ...f.slice(0, 29)])
      setItems(prev)
      persistItems(prev)
      return h.slice(0, -1)
    })
  }, [persistItems])

  const redo = useCallback(() => {
    setFuture((f) => {
      if (f.length === 0) return f
      const next = f[0]
      setHistory((h) => [...h.slice(-29), itemsRef.current])
      setItems(next)
      persistItems(next)
      return f.slice(1)
    })
  }, [persistItems])

  const deleteSelected = useCallback(() => {
    if (!selectedId) return
    commitItems(itemsRef.current.filter((x) => x.id !== selectedId))
    setSelectedId(null)
  }, [selectedId, commitItems])

  const clearAll = useCallback(() => {
    if (itemsRef.current.length === 0) return
    commitItems([])
    setSelectedId(null)
    setDraft(null)
  }, [commitItems])

  // Keyboard shortcuts (Esc, Delete/Backspace, Ctrl+Z, Ctrl+Y)
  useEffect(() => {
    const onKey = (e: KeyboardEvent) => {
      const target = e.target as HTMLElement | null
      if (target && (target.tagName === 'INPUT' || target.tagName === 'TEXTAREA' || target.isContentEditable)) return
      if (e.key === 'Escape') {
        setDraft(null)
        setTool('cursor')
        setSelectedId(null)
      } else if ((e.key === 'Delete' || e.key === 'Backspace') && selectedId) {
        e.preventDefault()
        deleteSelected()
      } else if ((e.ctrlKey || e.metaKey) && e.key.toLowerCase() === 'z' && !e.shiftKey) {
        if (history.length > 0) {
          e.preventDefault()
          undo()
        }
      } else if (
        (e.ctrlKey || e.metaKey) &&
        (e.key.toLowerCase() === 'y' || (e.shiftKey && e.key.toLowerCase() === 'z'))
      ) {
        if (future.length > 0) {
          e.preventDefault()
          redo()
        }
      }
    }
    window.addEventListener('keydown', onKey)
    return () => window.removeEventListener('keydown', onKey)
  }, [selectedId, deleteSelected, undo, redo, history.length, future.length])

  // Disable chart drag pan while dragging a selected drawing or actively drawing
  const setChartPanEnabled = useCallback(
    (enabled: boolean) => {
      if (!chart) return
      try {
        chart.applyOptions({
          handleScroll: { mouseWheel: true, pressedMouseMove: enabled, horzTouchDrag: enabled },
        })
      } catch {
        // chart disposed
      }
    },
    [chart]
  )

  useEffect(() => {
    setChartPanEnabled(tool === 'cursor')
  }, [tool, setChartPanEnabled])

  // Interactive pointer overlay for drawing, selecting, and dragging handles/bodies
  useEffect(() => {
    if (!containerEl || !chart || !series) return

    const getRelPos = (e: PointerEvent) => {
      const rect = containerEl.getBoundingClientRect()
      return { x: e.clientX - rect.left, y: e.clientY - rect.top, width: rect.width }
    }

    const onPointerDown = (e: PointerEvent) => {
      if (e.button !== 0 || hidden) return
      const { x, y, width } = getRelPos(e)
      const pt = screenToPoint(chart, series, barsRef.current, x, y, magnet)
      if (!pt) return

      if (tool !== 'cursor') {
        e.stopPropagation()
        if (tool === 'text') {
          setTextModal({ pt, value: '關鍵支撐 / 壓力' })
          return
        }
        const need = requiredPoints(tool)
        if (!draftRef.current) {
          if (need === 1) {
            const created: ChartDrawingItem = {
              id: makeId(),
              type: tool,
              points: [pt],
              color: activeColor,
              lineWidth: activeWidth,
              dashed: activeDashed,
            }
            commitItems([...itemsRef.current, created])
            setSelectedId(created.id)
            setTool('cursor')
          } else {
            setDraft({
              id: makeId(),
              type: tool,
              points: [pt, pt],
              color: activeColor,
              lineWidth: activeWidth,
              dashed: activeDashed,
            })
          }
        } else {
          const cur = draftRef.current
          if (cur.points.length < need) {
            setDraft({ ...cur, points: [...cur.points, pt] })
          } else {
            const finalized: ChartDrawingItem = {
              ...cur,
              points: [...cur.points.slice(0, need - 1), pt],
            }
            commitItems([...itemsRef.current, finalized])
            setDraft(null)
            setSelectedId(finalized.id)
            setTool('cursor')
          }
        }
        return
      }

      // Cursor mode: hit test existing drawings
      const hit = hitTestDrawings(chart, series, barsRef.current, itemsRef.current, x, y, width)
      if (hit) {
        e.stopPropagation()
        setSelectedId(hit.id)
        const target = itemsRef.current.find((it) => it.id === hit.id)
        if (target && !target.locked) {
          setChartPanEnabled(false)
          dragRef.current = {
            id: hit.id,
            handleIndex: hit.handleIndex,
            startX: x,
            startY: y,
            origPoints: target.points.map((p) => ({ ...p })),
            origSnapshot: itemsRef.current,
            moved: false,
          }
        }
      } else {
        setSelectedId(null)
      }
    }

    const onPointerMove = (e: PointerEvent) => {
      const { x, y } = getRelPos(e)
      if (draftRef.current) {
        const pt = screenToPoint(chart, series, barsRef.current, x, y, magnet)
        if (!pt) return
        const cur = draftRef.current
        const nextPts = [...cur.points]
        nextPts[nextPts.length - 1] = pt
        setDraft({ ...cur, points: nextPts })
        return
      }
      const drag = dragRef.current
      if (!drag) return
      const dx = x - drag.startX
      const dy = y - drag.startY
      if (!drag.moved && Math.hypot(dx, dy) < 3) return
      drag.moved = true

      const nextList = itemsRef.current.map((it) => {
        if (it.id !== drag.id) return it
        if (drag.handleIndex != null) {
          const pt = screenToPoint(chart, series, barsRef.current, x, y, magnet)
          if (!pt) return it
          const pts = it.points.map((p, idx) => (idx === drag.handleIndex ? pt : p))
          return { ...it, points: pts }
        }
        // Whole shape drag
        const shifted: ChartDrawingPoint[] = drag.origPoints.map((op) => {
          const ox = timeToScreenX(chart, barsRef.current, op.time)
          const oy = series.priceToCoordinate(op.price)
          if (ox == null || oy == null) return op
          const np = screenToPoint(chart, series, barsRef.current, ox + dx, oy + dy, false)
          return np ?? op
        })
        return { ...it, points: shifted }
      })
      setItems(nextList)
    }

    const onPointerUp = () => {
      const drag = dragRef.current
      if (!drag) return
      dragRef.current = null
      setChartPanEnabled(tool === 'cursor')
      if (drag.moved) {
        commitItems(itemsRef.current, drag.origSnapshot)
      }
    }

    containerEl.addEventListener('pointerdown', onPointerDown, true)
    window.addEventListener('pointermove', onPointerMove)
    window.addEventListener('pointerup', onPointerUp)
    return () => {
      containerEl.removeEventListener('pointerdown', onPointerDown, true)
      window.removeEventListener('pointermove', onPointerMove)
      window.removeEventListener('pointerup', onPointerUp)
    }
  }, [containerEl, chart, series, tool, magnet, hidden, activeColor, activeWidth, activeDashed, commitItems, setChartPanEnabled])

  const selectedItem = items.find((i) => i.id === selectedId) || null
  const updateSelected = (patch: Partial<ChartDrawingItem>) => {
    if (!selectedItem) return
    commitItems(items.map((it) => (it.id === selectedItem.id ? { ...it, ...patch } : it)))
  }

  const TOOLS: Array<{ id: ChartDrawingTool; label: string; icon: typeof MousePointer2 }> = [
    { id: 'cursor', label: '選取 / 拖曳 (Esc)', icon: MousePointer2 },
    { id: 'trendline', label: '趨勢線', icon: TrendingUp },
    { id: 'hline', label: '水平價位線（可一鍵填價）', icon: Minus },
    { id: 'hray', label: '水平射線', icon: ArrowRight },
    { id: 'channel', label: '平行通道（點 3 下）', icon: SlidersHorizontal },
    { id: 'fib', label: '費波那契回撤', icon: GitCommitHorizontal },
    { id: 'rect', label: '矩形區間', icon: Square },
    { id: 'measure', label: '漲跌幅與 K 棒測距', icon: Ruler },
    { id: 'text', label: '文字註記', icon: Type },
  ]

  return (
    <>
      {/* Left TradingView-style Compact Vertical Drawing Rail */}
      <div
        className="absolute left-1.5 top-8 z-20 flex flex-col items-center gap-0.5 rounded-lg border border-[#2A2E39]/90 bg-[#0E1013]/92 p-1 shadow-lg backdrop-blur-sm"
        data-testid="chart-drawing-toolbar"
      >
        {TOOLS.map((t) => {
          const Icon = t.icon
          const active = tool === t.id
          return (
            <button
              key={t.id}
              type="button"
              title={t.label}
              data-tool={t.id}
              onClick={() => {
                setDraft(null)
                setTool(t.id)
              }}
              className={`flex h-6 w-6 items-center justify-center rounded transition ${
                active
                  ? 'bg-[#F96A24] text-[#0B0C0E] shadow-sm'
                  : 'text-[#848E9C] hover:bg-[#1E222B] hover:text-white'
              }`}
            >
              <Icon className="h-3.5 w-3.5" />
            </button>
          )
        })}
        <div className="my-0.5 h-px w-4 bg-[#2A2E39]" />
        <button
          type="button"
          title={`OHLC 磁吸：${magnet ? '開' : '關'}`}
          onClick={() => setMagnet((v) => !v)}
          className={`flex h-6 w-6 items-center justify-center rounded transition ${
            magnet ? 'bg-sky-500/20 text-sky-400' : 'text-[#848E9C] hover:bg-[#1E222B] hover:text-white'
          }`}
        >
          <Magnet className="h-3.5 w-3.5" />
        </button>
        <button
          type="button"
          title="復原 (Ctrl+Z)"
          disabled={history.length === 0}
          onClick={undo}
          className="flex h-6 w-6 items-center justify-center rounded text-[#848E9C] transition hover:bg-[#1E222B] hover:text-white disabled:opacity-30"
        >
          <Undo2 className="h-3.5 w-3.5" />
        </button>
        <button
          type="button"
          title="重做 (Ctrl+Y)"
          disabled={future.length === 0}
          onClick={redo}
          className="flex h-6 w-6 items-center justify-center rounded text-[#848E9C] transition hover:bg-[#1E222B] hover:text-white disabled:opacity-30"
        >
          <Redo2 className="h-3.5 w-3.5" />
        </button>
        <button
          type="button"
          title={hidden ? '顯示全部畫線' : '暫時隱藏全部畫線'}
          onClick={() => setHidden((v) => !v)}
          className={`flex h-6 w-6 items-center justify-center rounded transition ${
            hidden ? 'bg-amber-500/20 text-amber-300' : 'text-[#848E9C] hover:bg-[#1E222B] hover:text-white'
          }`}
        >
          {hidden ? <EyeOff className="h-3.5 w-3.5" /> : <Eye className="h-3.5 w-3.5" />}
        </button>
        <button
          type="button"
          title="清除此標的全部畫線"
          disabled={items.length === 0}
          onClick={clearAll}
          className="flex h-6 w-6 items-center justify-center rounded text-[#848E9C] transition hover:bg-rose-500/20 hover:text-rose-400 disabled:opacity-30"
        >
          <Trash2 className="h-3.5 w-3.5" />
        </button>
      </div>

      {/* Active Drawing Prompt Pill */}
      {tool !== 'cursor' && (
        <div className="pointer-events-none absolute left-11 top-2 z-20 flex items-center gap-1.5 rounded border border-[#F96A24]/45 bg-[#0E1013]/92 px-2 py-0.5 text-[10px] text-[#EAECEF]">
          <Crosshair className="h-3 w-3 text-[#F96A24]" />
          <span>
            {TOOLS.find((t) => t.id === tool)?.label} — 請點擊圖表定位（Esc 取消）
          </span>
        </div>
      )}

      {/* Floating Style & One-Click Trade Prefill Bar for Selected Drawing */}
      {selectedItem && (
        <div
          className="absolute right-14 top-2 z-20 flex flex-wrap items-center gap-1.5 rounded-lg border border-[#2A2E39] bg-[#0E1013]/95 px-2 py-1 text-[10px] text-[#EAECEF] shadow-xl backdrop-blur"
          data-testid="chart-drawing-stylebar"
        >
          <div className="flex items-center gap-1">
            {COLOR_PRESETS.map((c) => (
              <button
                key={c}
                type="button"
                onClick={() => {
                  setActiveColor(c)
                  updateSelected({ color: c })
                }}
                className={`h-3.5 w-3.5 rounded-full border ${
                  selectedItem.color === c ? 'border-white scale-110' : 'border-transparent'
                }`}
                style={{ backgroundColor: c }}
              />
            ))}
          </div>
          <div className="h-3.5 w-px bg-[#2A2E39]" />
          {[1, 2, 3].map((w) => (
            <button
              key={w}
              type="button"
              onClick={() => {
                setActiveWidth(w)
                updateSelected({ lineWidth: w })
              }}
              className={`rounded px-1.5 py-0.5 ${
                selectedItem.lineWidth === w ? 'bg-[#F96A24] text-black font-bold' : 'text-[#848E9C] hover:text-white'
              }`}
            >
              {w}px
            </button>
          ))}
          <button
            type="button"
            onClick={() => {
              const next = !selectedItem.dashed
              setActiveDashed(next)
              updateSelected({ dashed: next })
            }}
            className={`rounded px-1.5 py-0.5 ${
              selectedItem.dashed ? 'bg-[#22252C] text-[#F96A24]' : 'text-[#848E9C] hover:text-white'
            }`}
          >
            {selectedItem.dashed ? '虛線' : '實線'}
          </button>

          {/* One-click price prefill for Horizontal Line / Ray */}
          {(selectedItem.type === 'hline' || selectedItem.type === 'hray') &&
            selectedItem.points[0] &&
            onPrefillLimitPrice && (
              <>
                <div className="h-3.5 w-px bg-[#2A2E39]" />
                <button
                  type="button"
                  onClick={() => onPrefillLimitPrice(selectedItem.points[0].price, 'BUY')}
                  className="rounded bg-emerald-500/20 px-1.5 py-0.5 font-semibold text-emerald-300 hover:bg-emerald-500/35"
                >
                  帶入限價買
                </button>
                <button
                  type="button"
                  onClick={() => onPrefillLimitPrice(selectedItem.points[0].price, 'SELL')}
                  className="rounded bg-rose-500/20 px-1.5 py-0.5 font-semibold text-rose-300 hover:bg-rose-500/35"
                >
                  帶入限價賣
                </button>
                {onPrefillProtectionPrice && (
                  <button
                    type="button"
                    onClick={() => onPrefillProtectionPrice(selectedItem.points[0].price)}
                    className="rounded bg-amber-500/20 px-1.5 py-0.5 font-semibold text-amber-300 hover:bg-amber-500/35"
                  >
                    設止盈止損
                  </button>
                )}
              </>
            )}

          <button
            type="button"
            onClick={deleteSelected}
            title="刪除選取畫線 (Del)"
            className="ml-0.5 rounded p-0.5 text-rose-400 hover:bg-rose-500/20"
          >
            <Trash2 className="h-3.5 w-3.5" />
          </button>
        </div>
      )}

      {/* Inline Text Callout Input Modal */}
      {textModal && (
        <div className="absolute inset-0 z-30 flex items-center justify-center bg-black/45">
          <div className="w-64 rounded-lg border border-[#2A2E39] bg-[#14161B] p-3 shadow-2xl">
            <div className="text-xs font-semibold text-white">新增圖表文字註記</div>
            <input
              type="text"
              autoFocus
              value={textModal.value}
              onChange={(e) => setTextModal({ ...textModal, value: e.target.value })}
              onKeyDown={(e) => {
                if (e.key === 'Enter' && textModal.value.trim()) {
                  const created: ChartDrawingItem = {
                    id: makeId(),
                    type: 'text',
                    points: [textModal.pt],
                    color: activeColor,
                    lineWidth: 1.5,
                    text: textModal.value.trim().slice(0, 60),
                  }
                  commitItems([...itemsRef.current, created])
                  setSelectedId(created.id)
                  setTextModal(null)
                  setTool('cursor')
                } else if (e.key === 'Escape') {
                  setTextModal(null)
                }
              }}
              className="mt-2 w-full rounded border border-[#2A2E39] bg-[#0B0C0E] px-2 py-1 text-xs text-white outline-none focus:border-[#F96A24]"
            />
            <div className="mt-2.5 flex justify-end gap-1.5">
              <button
                type="button"
                onClick={() => setTextModal(null)}
                className="rounded px-2 py-1 text-[11px] text-[#848E9C] hover:text-white"
              >
                取消
              </button>
              <button
                type="button"
                onClick={() => {
                  if (!textModal.value.trim()) return
                  const created: ChartDrawingItem = {
                    id: makeId(),
                    type: 'text',
                    points: [textModal.pt],
                    color: activeColor,
                    lineWidth: 1.5,
                    text: textModal.value.trim().slice(0, 60),
                  }
                  commitItems([...itemsRef.current, created])
                  setSelectedId(created.id)
                  setTextModal(null)
                  setTool('cursor')
                }}
                className="rounded bg-[#F96A24] px-2.5 py-1 text-[11px] font-semibold text-black"
              >
                確定
              </button>
            </div>
          </div>
        </div>
      )}
    </>
  )
}
