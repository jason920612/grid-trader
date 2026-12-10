import { useCallback, useEffect, useRef, useState, type ReactNode } from 'react'
import {
  Eye,
  EyeOff,
  GripHorizontal,
  LayoutGrid,
  Lock,
  Maximize2,
  Minimize2,
  RotateCcw,
  Unlock,
} from 'lucide-react'
import { api } from '../api'
import type { TerminalPanelId, TerminalPresetId, TerminalWorkspaceConfig } from '../types'

const STORAGE_KEY = 'gt_terminal_workspace_v1'

export const PRESET_LAYOUTS: Record<TerminalPresetId, TerminalWorkspaceConfig> = {
  standard: {
    version: 1,
    preset: 'standard',
    locked: false,
    leftRatio: 0.74,
    chartRatio: 0.77,
    topHeightRatio: 540,
    visible: { chart: true, market_book: true, trade_panel: true, bottom_dock: true },
    orderTop: ['chart', 'market_book', 'trade_panel'],
    maximized: null,
  },
  big_chart: {
    version: 1,
    preset: 'big_chart',
    locked: false,
    leftRatio: 0.78,
    chartRatio: 0.84,
    topHeightRatio: 640,
    visible: { chart: true, market_book: false, trade_panel: true, bottom_dock: true },
    orderTop: ['chart', 'market_book', 'trade_panel'],
    maximized: null,
  },
  focus_order: {
    version: 1,
    preset: 'focus_order',
    locked: false,
    leftRatio: 0.62,
    chartRatio: 0.72,
    topHeightRatio: 560,
    visible: { chart: true, market_book: true, trade_panel: true, bottom_dock: true },
    orderTop: ['trade_panel', 'chart', 'market_book'],
    maximized: null,
  },
}

function sanitizeConfig(raw: Partial<TerminalWorkspaceConfig> | null | undefined): TerminalWorkspaceConfig {
  const base = PRESET_LAYOUTS.standard
  if (!raw || typeof raw !== 'object') return base
  const clamp = (v: unknown, lo: number, hi: number, fb: number) =>
    typeof v === 'number' && Number.isFinite(v) ? Math.min(hi, Math.max(lo, v)) : fb
  const vis = raw.visible && typeof raw.visible === 'object' ? raw.visible : base.visible
  const validTop: ('chart' | 'market_book' | 'trade_panel')[] = ['chart', 'market_book', 'trade_panel']
  const ord =
    Array.isArray(raw.orderTop) &&
    raw.orderTop.length === 3 &&
    validTop.every((k) => raw.orderTop!.includes(k))
      ? (raw.orderTop as ('chart' | 'market_book' | 'trade_panel')[])
      : base.orderTop
  return {
    version: 1,
    preset:
      raw.preset === 'standard' || raw.preset === 'big_chart' || raw.preset === 'focus_order' || raw.preset === 'custom'
        ? raw.preset
        : 'standard',
    locked: Boolean(raw.locked),
    leftRatio: clamp(raw.leftRatio, 0.45, 0.85, base.leftRatio),
    chartRatio: clamp(raw.chartRatio, 0.52, 0.88, base.chartRatio),
    topHeightRatio: clamp(raw.topHeightRatio, 380, 780, base.topHeightRatio),
    visible: {
      chart: vis.chart !== false,
      market_book: vis.market_book !== false,
      trade_panel: vis.trade_panel !== false,
      bottom_dock: vis.bottom_dock !== false,
    },
    orderTop: ord,
    maximized:
      raw.maximized === 'chart' ||
      raw.maximized === 'market_book' ||
      raw.maximized === 'trade_panel' ||
      raw.maximized === 'bottom_dock'
        ? raw.maximized
        : null,
  }
}

export function useTerminalWorkspace() {
  const [config, setConfig] = useState<TerminalWorkspaceConfig>(() => {
    try {
      const local = localStorage.getItem(STORAGE_KEY)
      if (local) return sanitizeConfig(JSON.parse(local))
    } catch {
      // ignore
    }
    return PRESET_LAYOUTS.standard
  })
  const saveTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null)

  useEffect(() => {
    let cancelled = false
    api
      .getTerminalLayouts()
      .then((res) => {
        if (!cancelled && res && Object.keys(res).length > 0) {
          const clean = sanitizeConfig(res)
          setConfig(clean)
          try {
            localStorage.setItem(STORAGE_KEY, JSON.stringify(clean))
          } catch {
            // ignore
          }
        }
      })
      .catch(() => {
        // localStorage fallback active
      })
    return () => {
      cancelled = true
    }
  }, [])

  const updateConfig = useCallback((updater: (prev: TerminalWorkspaceConfig) => TerminalWorkspaceConfig) => {
    setConfig((prev) => {
      const next = sanitizeConfig(updater(prev))
      try {
        localStorage.setItem(STORAGE_KEY, JSON.stringify(next))
      } catch {
        // ignore
      }
      if (saveTimerRef.current) clearTimeout(saveTimerRef.current)
      saveTimerRef.current = setTimeout(() => {
        api.saveTerminalLayouts(next).catch(() => {
          // keep local copy
        })
      }, 400)
      return next
    })
  }, [])

  return { config, updateConfig }
}

interface TerminalWorkspaceLayoutProps {
  config: TerminalWorkspaceConfig
  onUpdateConfig: (updater: (prev: TerminalWorkspaceConfig) => TerminalWorkspaceConfig) => void
  topTickerBar: ReactNode
  chartPanel: ReactNode
  marketBookPanel: ReactNode
  tradePanel: ReactNode
  bottomDockPanel: ReactNode
}

const PANEL_LABELS: Record<TerminalPanelId, string> = {
  chart: 'K 線圖表',
  market_book: '盤口 / 深度',
  trade_panel: '機器人 / 現貨交易',
  bottom_dock: '訂單與持倉',
}

// CR-P2-13: Single-tree responsive mount prevents hidden duplicate RightTradePanel / ChartDrawingLayer instances.
function useIsDesktopWorkspace(): boolean {
  const [isDesktop, setIsDesktop] = useState(() =>
    typeof window !== 'undefined' ? window.innerWidth >= 1024 : true
  )
  useEffect(() => {
    const mq = window.matchMedia('(min-width: 1024px)')
    const onChange = (e: MediaQueryListEvent) => setIsDesktop(e.matches)
    setIsDesktop(mq.matches)
    mq.addEventListener('change', onChange)
    return () => mq.removeEventListener('change', onChange)
  }, [])
  return isDesktop
}

export function TerminalWorkspaceLayout({
  config,
  onUpdateConfig,
  topTickerBar,
  chartPanel,
  marketBookPanel,
  tradePanel,
  bottomDockPanel,
}: TerminalWorkspaceLayoutProps) {
  const isDesktop = useIsDesktopWorkspace()
  const topRowRef = useRef<HTMLDivElement | null>(null)
  const [dragPanel, setDragPanel] = useState<'chart' | 'market_book' | 'trade_panel' | null>(null)
  const [dropTarget, setDropTarget] = useState<'chart' | 'market_book' | 'trade_panel' | null>(null)

  const startHorizontalDrag = (
    which: 'sash1' | 'sash2',
    e: React.PointerEvent<HTMLDivElement>
  ) => {
    if (config.locked) return
    const row = topRowRef.current
    if (!row) return
    e.preventDefault()
    const rect = row.getBoundingClientRect()
    const totalW = Math.max(rect.width, 600)
    const startX = e.clientX
    const origLeft = config.leftRatio
    const origChart = config.chartRatio

    const onMove = (mv: PointerEvent) => {
      const dx = mv.clientX - startX
      const deltaFrac = dx / totalW
      onUpdateConfig((prev) => {
        if (which === 'sash2') {
          return { ...prev, preset: 'custom', leftRatio: Math.min(0.84, Math.max(0.48, origLeft + deltaFrac)) }
        }
        return {
          ...prev,
          preset: 'custom',
          chartRatio: Math.min(0.86, Math.max(0.54, origChart + deltaFrac / Math.max(origLeft, 0.4))),
        }
      })
    }
    const onUp = () => {
      window.removeEventListener('pointermove', onMove)
      window.removeEventListener('pointerup', onUp)
    }
    window.addEventListener('pointermove', onMove)
    window.addEventListener('pointerup', onUp)
  }

  const startVerticalDrag = (e: React.PointerEvent<HTMLDivElement>) => {
    if (config.locked) return
    e.preventDefault()
    const startY = e.clientY
    const origH = config.topHeightRatio
    const onMove = (mv: PointerEvent) => {
      const dy = mv.clientY - startY
      onUpdateConfig((prev) => ({
        ...prev,
        preset: 'custom',
        topHeightRatio: Math.min(780, Math.max(380, Math.round(origH + dy))),
      }))
    }
    const onUp = () => {
      window.removeEventListener('pointermove', onMove)
      window.removeEventListener('pointerup', onUp)
    }
    window.addEventListener('pointermove', onMove)
    window.addEventListener('pointerup', onUp)
  }

  const swapTopPanels = (a: 'chart' | 'market_book' | 'trade_panel', b: 'chart' | 'market_book' | 'trade_panel') => {
    if (a === b || config.locked) return
    onUpdateConfig((prev) => {
      const next = [...prev.orderTop] as ('chart' | 'market_book' | 'trade_panel')[]
      const ia = next.indexOf(a)
      const ib = next.indexOf(b)
      if (ia >= 0 && ib >= 0) {
        ;[next[ia], next[ib]] = [next[ib], next[ia]]
      }
      return { ...prev, preset: 'custom', orderTop: next }
    })
  }

  const renderTileHeader = (id: TerminalPanelId, draggableTop: boolean) => {
    const isMax = config.maximized === id
    return (
      <div
        draggable={draggableTop && !config.locked}
        onDragStart={() => {
          if (draggableTop && !config.locked) setDragPanel(id as 'chart' | 'market_book' | 'trade_panel')
        }}
        onDragEnd={() => {
          setDragPanel(null)
          setDropTarget(null)
        }}
        onDragOver={(e) => {
          if (draggableTop && dragPanel && dragPanel !== id && !config.locked) {
            e.preventDefault()
            setDropTarget(id as 'chart' | 'market_book' | 'trade_panel')
          }
        }}
        onDragLeave={() => {
          if (dropTarget === id) setDropTarget(null)
        }}
        onDrop={(e) => {
          if (draggableTop && dragPanel && dragPanel !== id && !config.locked) {
            e.preventDefault()
            swapTopPanels(dragPanel, id as 'chart' | 'market_book' | 'trade_panel')
          }
          setDragPanel(null)
          setDropTarget(null)
        }}
        className={`hidden items-center justify-between border-b border-[#1D2027] bg-[#0E1013] px-2.5 py-1 text-[10px] text-[#848E9C] lg:flex ${
          draggableTop && !config.locked ? 'cursor-grab active:cursor-grabbing' : ''
        } ${dropTarget === id ? 'ring-1 ring-inset ring-[#F96A24] bg-[#F96A24]/10' : ''}`}
      >
        <div className="flex items-center gap-1.5 font-semibold">
          {draggableTop && !config.locked && <GripHorizontal className="h-3 w-3 text-[#5E6673]" />}
          <span>{PANEL_LABELS[id]}</span>
        </div>
        <div className="flex items-center gap-1">
          <button
            type="button"
            title={isMax ? '還原視窗' : '單格最大化'}
            onClick={() =>
              onUpdateConfig((prev) => ({ ...prev, maximized: prev.maximized === id ? null : id }))
            }
            className="rounded p-0.5 text-[#848E9C] hover:bg-[#22252C] hover:text-white"
          >
            {isMax ? <Minimize2 className="h-3 w-3" /> : <Maximize2 className="h-3 w-3" />}
          </button>
          {!config.locked && id !== 'chart' && (
            <button
              type="button"
              title={`隱藏 ${PANEL_LABELS[id]}`}
              onClick={() =>
                onUpdateConfig((prev) => ({
                  ...prev,
                  preset: 'custom',
                  maximized: prev.maximized === id ? null : prev.maximized,
                  visible: { ...prev.visible, [id]: false },
                }))
              }
              className="rounded p-0.5 text-[#848E9C] hover:bg-[#22252C] hover:text-white"
            >
              <EyeOff className="h-3 w-3" />
            </button>
          )}
        </div>
      </div>
    )
  }

  const visibleTop = config.orderTop.filter((id) => config.visible[id])
  const panelMap: Record<'chart' | 'market_book' | 'trade_panel', ReactNode> = {
    chart: (
      <div className="flex h-full min-h-0 min-w-0 flex-col overflow-hidden bg-[#121316]">
        {renderTileHeader('chart', true)}
        <div className="flex min-h-0 flex-1 flex-col overflow-hidden">{chartPanel}</div>
      </div>
    ),
    market_book: (
      <div className="flex h-full min-h-0 min-w-0 flex-col overflow-hidden bg-[#121316]">
        {renderTileHeader('market_book', true)}
        <div className="min-h-0 flex-1 overflow-y-auto">{marketBookPanel}</div>
      </div>
    ),
    trade_panel: (
      <div className="flex h-full min-h-0 min-w-0 flex-col overflow-hidden bg-[#121316]">
        {renderTileHeader('trade_panel', true)}
        <div className="min-h-0 flex-1 overflow-y-auto">{tradePanel}</div>
      </div>
    ),
  }

  // Compute desktop percentage widths for visible top columns
  const getColWidthPct = (id: 'chart' | 'market_book' | 'trade_panel'): number => {
    if (visibleTop.length === 1) return 100
    const hasTrade = visibleTop.includes('trade_panel')
    const hasChart = visibleTop.includes('chart')
    const hasBook = visibleTop.includes('market_book')
    const tradePct = hasTrade ? (1 - config.leftRatio) * 100 : 0
    const leftPct = 100 - tradePct
    if (id === 'trade_panel') return tradePct
    if (hasChart && hasBook) {
      return id === 'chart' ? leftPct * config.chartRatio : leftPct * (1 - config.chartRatio)
    }
    return leftPct
  }

  return (
    <div className="flex flex-col gap-1">
      {/* Desktop Customizable Workspace Preset & Panel Bar */}
      <div
        className="hidden flex-wrap items-center justify-between gap-2 border-b border-[#22252C] bg-[#0E1013] px-3 py-1 text-[11px] lg:flex"
        data-testid="terminal-workspace-toolbar"
      >
        <div className="flex items-center gap-1.5">
          <LayoutGrid className="h-3.5 w-3.5 text-[#F96A24]" />
          <span className="font-semibold text-[#848E9C]">排版預設：</span>
          {(
            [
              ['standard', '標準三欄'],
              ['big_chart', '大圖看盤'],
              ['focus_order', '專注下單'],
            ] as const
          ).map(([pid, lbl]) => (
            <button
              key={pid}
              type="button"
              data-preset={pid}
              onClick={() => onUpdateConfig(() => ({ ...PRESET_LAYOUTS[pid] }))}
              className={`rounded px-2 py-0.5 font-medium transition ${
                config.preset === pid
                  ? 'bg-[#F96A24] text-black font-bold'
                  : 'bg-[#16181D] text-[#848E9C] hover:text-white'
              }`}
            >
              {lbl}
            </button>
          ))}
        </div>

        <div className="flex items-center gap-1.5">
          <span className="text-[#5E6673]">顯示區塊：</span>
          {(['chart', 'market_book', 'trade_panel', 'bottom_dock'] as const).map((pid) => {
            const on = config.visible[pid]
            return (
              <button
                key={pid}
                type="button"
                disabled={pid === 'chart' && on}
                onClick={() =>
                  onUpdateConfig((prev) => ({
                    ...prev,
                    preset: 'custom',
                    visible: { ...prev.visible, [pid]: !prev.visible[pid] },
                  }))
                }
                className={`inline-flex items-center gap-1 rounded px-2 py-0.5 text-[10px] transition ${
                  on
                    ? 'bg-[#22252C] text-[#EAECEF]'
                    : 'bg-[#14161B] text-[#5E6673] hover:text-[#EAECEF]'
                }`}
              >
                {on ? <Eye className="h-3 w-3 text-[#F96A24]" /> : <EyeOff className="h-3 w-3" />}
                {PANEL_LABELS[pid]}
              </button>
            )
          })}
          <div className="mx-1 h-3.5 w-px bg-[#22252C]" />
          <button
            type="button"
            onClick={() => onUpdateConfig((prev) => ({ ...prev, locked: !prev.locked }))}
            data-testid="workspace-lock-btn"
            className={`inline-flex items-center gap-1 rounded px-2 py-0.5 text-[10px] font-medium transition ${
              config.locked
                ? 'bg-amber-500/20 text-amber-300'
                : 'bg-[#16181D] text-[#848E9C] hover:text-white'
            }`}
          >
            {config.locked ? <Lock className="h-3 w-3" /> : <Unlock className="h-3 w-3" />}
            {config.locked ? '已鎖定' : '可拖曳調整'}
          </button>
          <button
            type="button"
            onClick={() => onUpdateConfig(() => ({ ...PRESET_LAYOUTS.standard }))}
            data-testid="workspace-reset-btn"
            className="inline-flex items-center gap-1 rounded bg-[#16181D] px-2 py-0.5 text-[10px] text-[#848E9C] hover:text-white"
          >
            <RotateCcw className="h-3 w-3" /> 重設
          </button>
        </div>
      </div>

      {/* Top Ticker / Stats Strip */}
      {topTickerBar}

      {/* Desktop Customizable Docking Split-Pane Workspace (>= lg) vs Mobile Vertical Layout (< lg): single-tree mount! */}
      {isDesktop ? (
      <div className="flex flex-col gap-0">
        {config.maximized ? (
          <div className="min-h-[620px] flex-1">
            {config.maximized === 'bottom_dock' ? (
              <div className="flex h-full flex-col bg-[#121316]">
                {renderTileHeader('bottom_dock', false)}
                {bottomDockPanel}
              </div>
            ) : (
              panelMap[config.maximized]
            )}
          </div>
        ) : (
          <>
            {/* Top Resizable Row */}
            <div
              ref={topRowRef}
              className="flex w-full overflow-hidden"
              style={{ height: `${config.topHeightRatio}px` }}
            >
              {visibleTop.map((pid, idx) => (
                <div
                  key={pid}
                  className="flex h-full min-w-0"
                  style={{ width: `${getColWidthPct(pid)}%` }}
                >
                  <div className="h-full min-w-0 flex-1 overflow-hidden">{panelMap[pid]}</div>
                  {idx < visibleTop.length - 1 && (
                    <div
                      onPointerDown={(e) =>
                        startHorizontalDrag(idx === 0 && visibleTop.length === 3 ? 'sash1' : 'sash2', e)
                      }
                      title={config.locked ? '排版已鎖定' : '左右拖曳調整欄寬'}
                      className={`w-1.5 shrink-0 bg-[#0B0C0E] transition ${
                        config.locked
                          ? 'cursor-default'
                          : 'cursor-col-resize hover:bg-[#F96A24]/70 active:bg-[#F96A24]'
                      }`}
                    />
                  )}
                </div>
              ))}
            </div>

            {/* Vertical Sash between Top Workspace & Bottom Dock */}
            {config.visible.bottom_dock && (
              <>
                <div
                  onPointerDown={startVerticalDrag}
                  title={config.locked ? '排版已鎖定' : '上下拖曳調整圖表與底欄高度'}
                  className={`h-1.5 w-full bg-[#0B0C0E] transition ${
                    config.locked
                      ? 'cursor-default'
                      : 'cursor-row-resize hover:bg-[#F96A24]/70 active:bg-[#F96A24]'
                  }`}
                />
                <div className="bg-[#121316]">
                  {renderTileHeader('bottom_dock', false)}
                  {bottomDockPanel}
                </div>
              </>
            )}
          </>
        )}
      </div>
      ) : (
      /* Mobile Vertical Layout (< lg): clean single-column, zero horizontal overflow */
      <div className="flex flex-col gap-1">
        <div className="min-w-0 overflow-hidden bg-[#121316]">{chartPanel}</div>
        <div className="min-w-0 overflow-hidden bg-[#121316]">{tradePanel}</div>
        <div className="min-w-0 overflow-hidden bg-[#121316]">{bottomDockPanel}</div>
      </div>
      )}
    </div>
  )
}
