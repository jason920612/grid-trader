import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import {
  ArrowDown,
  ArrowUp,
  ChevronLeft,
  ChevronRight,
  Filter,
  RefreshCw,
  RotateCcw,
  Search,
  Sparkles,
  Star,
  X,
} from 'lucide-react'
import { api } from '../api'
import type {
  BrokerType,
  ColorScheme,
  CurrencyType,
  ScreenerMeta,
  ScreenerPreset,
  ScreenerQueryParams,
  ScreenerSectorCount,
  ScreenerStockItem,
} from '../types'
import { fmtPrice, fmtSignedPct, getMarketColors, isTwAccount } from '../utils/format'

export interface StockScreenerPanelProps {
  accountId: BrokerType
  currency: CurrencyType
  colorScheme: ColorScheme
  watchlistSymbols: string[]
  onToggleWatchlist: (item: {
    symbol: string
    name_zh?: string
    sector?: string
    category?: string
    inWatchlist: boolean
  }) => Promise<void>
  onOpenTrade: (symbol: string, panelMode: 'bot' | 'spot') => void
  onNotify?: (msg: string) => void
  compact?: boolean
}

const PAGE_SIZE = 40

function parseOptNum(raw: string): number | null {
  const s = raw.trim()
  if (!s) return null
  const n = Number(s)
  return Number.isFinite(n) ? n : null
}

function fmtMarketCap(m: number | null, isTw: boolean): string {
  if (m == null || !Number.isFinite(m) || m <= 0) return '—'
  if (isTw) {
    // TWD millions -> 億 (1億 = 100M)
    const yi = m / 100
    if (yi >= 10000) return `${(yi / 10000).toFixed(2)} 兆`
    if (yi >= 100) return `${Math.round(yi).toLocaleString()} 億`
    return `${yi.toFixed(1)} 億`
  }
  // USD millions -> B / T
  const b = m / 1000
  if (b >= 1000) return `$${(b / 1000).toFixed(2)}T`
  if (b >= 10) return `$${b.toFixed(1)}B`
  return `$${b.toFixed(2)}B`
}

function fmtMetric(v: number | null, suffix = '', digits = 1): string {
  if (v == null || !Number.isFinite(v)) return '—'
  return `${v.toFixed(digits)}${suffix}`
}

export function StockScreenerPanel({
  accountId,
  currency,
  colorScheme,
  watchlistSymbols,
  onToggleWatchlist,
  onOpenTrade,
  onNotify,
  compact = false,
}: StockScreenerPanelProps) {
  const isTw = isTwAccount(accountId)
  const market = isTw ? 'TW' : 'US'
  const colors = getMarketColors(colorScheme)

  const [queryText, setQueryText] = useState('')
  const [debouncedQuery, setDebouncedQuery] = useState('')
  const [sector, setSector] = useState('all')
  const [assetType, setAssetType] = useState<'all' | 'stock' | 'etf'>('all')
  const [preset, setPreset] = useState('')
  const [onlyWatchlist, setOnlyWatchlist] = useState(false)
  const [showFilters, setShowFilters] = useState(false)

  // All 4 financial filter groups
  const [peMax, setPeMax] = useState('')
  const [pbMax, setPbMax] = useState('')
  const [yieldMin, setYieldMin] = useState('')
  const [revYoyMin, setRevYoyMin] = useState('')
  const [grossMarginMin, setGrossMarginMin] = useState('')
  const [roeMin, setRoeMin] = useState('')
  const [mcapMinDisplay, setMcapMinDisplay] = useState('') // TW: 億 TWD, US: 億美元 (B)
  const [drawdownAtLeast, setDrawdownAtLeast] = useState('') // positive % e.g. 15 -> drawdown_max = -15
  const [changeMin, setChangeMin] = useState('')
  const [changeMax, setChangeMax] = useState('')

  const [sortBy, setSortBy] = useState('market_cap')
  const [sortDir, setSortDir] = useState<'asc' | 'desc'>('desc')
  const [page, setPage] = useState(0)

  const [items, setItems] = useState<ScreenerStockItem[]>([])
  const [total, setTotal] = useState(0)
  const [sectors, setSectors] = useState<ScreenerSectorCount[]>([])
  const [presets, setPresets] = useState<ScreenerPreset[]>([])
  const [meta, setMeta] = useState<ScreenerMeta | null>(null)
  const [loading, setLoading] = useState(true)
  const [refreshingBtn, setRefreshingBtn] = useState(false)
  const [togglingSyms, setTogglingSyms] = useState<Record<string, boolean>>({})
  const [errMsg, setErrMsg] = useState('')
  const refreshTimerRef = useRef<ReturnType<typeof setTimeout> | null>(null)

  const watchlistSet = useMemo(
    () => new Set(watchlistSymbols.map((s) => s.toUpperCase())),
    [watchlistSymbols]
  )

  useEffect(() => {
    return () => {
      if (refreshTimerRef.current) clearTimeout(refreshTimerRef.current)
    }
  }, [])

  // Reset ALL filters (including numeric bounds whose units differ between TW 億 and US $B) when switching market
  useEffect(() => {
    setSector('all')
    setAssetType('all')
    setPreset('')
    setOnlyWatchlist(false)
    setQueryText('')
    setDebouncedQuery('')
    setPeMax('')
    setPbMax('')
    setYieldMin('')
    setRevYoyMin('')
    setGrossMarginMin('')
    setRoeMin('')
    setMcapMinDisplay('')
    setDrawdownAtLeast('')
    setChangeMin('')
    setChangeMax('')
    setSortBy('market_cap')
    setSortDir('desc')
    setPage(0)
  }, [market])

  // Debounce search text
  useEffect(() => {
    const t = setTimeout(() => {
      setDebouncedQuery(queryText.trim())
      setPage(0)
    }, 220)
    return () => clearTimeout(t)
  }, [queryText])

  const activeFilterCount = useMemo(() => {
    let n = 0
    for (const v of [
      peMax,
      pbMax,
      yieldMin,
      revYoyMin,
      grossMarginMin,
      roeMin,
      mcapMinDisplay,
      drawdownAtLeast,
      changeMin,
      changeMax,
    ]) {
      if (v.trim()) n += 1
    }
    return n
  }, [
    peMax,
    pbMax,
    yieldMin,
    revYoyMin,
    grossMarginMin,
    roeMin,
    mcapMinDisplay,
    drawdownAtLeast,
    changeMin,
    changeMax,
  ])

  const fetchSeqRef = useRef(0)

  const buildParams = useCallback((): ScreenerQueryParams => {
    const mcapVal = parseOptNum(mcapMinDisplay)
    const mcapM = mcapVal != null && mcapVal > 0 ? Math.round(mcapVal * (isTw ? 100 : 1000)) : null
    const ddVal = parseOptNum(drawdownAtLeast)
    const ddMax = ddVal != null && ddVal > 0 ? -Math.abs(ddVal) : null
    return {
      market,
      q: debouncedQuery || undefined,
      sector: sector !== 'all' ? sector : undefined,
      asset_type: assetType,
      preset: preset || undefined,
      only_watchlist: onlyWatchlist || undefined,
      pe_max: parseOptNum(peMax),
      pb_max: parseOptNum(pbMax),
      yield_min: parseOptNum(yieldMin),
      rev_yoy_min: parseOptNum(revYoyMin),
      gross_margin_min: parseOptNum(grossMarginMin),
      roe_min: parseOptNum(roeMin),
      market_cap_min_m: mcapM,
      drawdown_max: ddMax,
      change_min: parseOptNum(changeMin),
      change_max: parseOptNum(changeMax),
      sort_by: sortBy,
      sort_dir: sortDir,
      limit: PAGE_SIZE,
      offset: page * PAGE_SIZE,
    }
  }, [
    market,
    isTw,
    debouncedQuery,
    sector,
    assetType,
    preset,
    onlyWatchlist,
    peMax,
    pbMax,
    yieldMin,
    revYoyMin,
    grossMarginMin,
    roeMin,
    mcapMinDisplay,
    drawdownAtLeast,
    changeMin,
    changeMax,
    sortBy,
    sortDir,
    page,
  ])

  const loadStocks = useCallback(
    async (silent = false) => {
      const seq = ++fetchSeqRef.current
      if (!silent) setLoading(true)
      setErrMsg('')
      try {
        const res = await api.queryScreenerStocks(buildParams(), accountId)
        if (seq !== fetchSeqRef.current) return
        setItems(res.items || [])
        setTotal(res.total || 0)
        setSectors(res.sectors || [])
        setPresets(res.presets || [])
        setMeta(res.meta || null)
      } catch (e) {
        if (seq !== fetchSeqRef.current) return
        setErrMsg((e as Error).message)
      } finally {
        if (seq === fetchSeqRef.current) setLoading(false)
      }
    },
    [accountId, buildParams]
  )

  useEffect(() => {
    void loadStocks(false)
  }, [loadStocks])

  // Auto-poll silently while backend background refresh is in progress so full TW/US data lands automatically!
  useEffect(() => {
    if (!meta?.refreshing) return
    const timer = setInterval(() => {
      void loadStocks(true)
    }, 3500)
    return () => clearInterval(timer)
  }, [meta?.refreshing, loadStocks])

  const handleRefreshCache = async () => {
    if (refreshingBtn) return
    setRefreshingBtn(true)
    try {
      const res = await api.refreshScreener(market, accountId)
      setMeta(res.meta)
      onNotify?.(res.message)
      if (res.started) {
        if (refreshTimerRef.current) clearTimeout(refreshTimerRef.current)
        refreshTimerRef.current = setTimeout(() => {
          refreshTimerRef.current = null
          void loadStocks(true)
        }, 2500)
      }
    } catch (e) {
      onNotify?.(`觸發更新失敗：${(e as Error).message}`)
    } finally {
      setRefreshingBtn(false)
    }
  }

  const handleClearFilters = () => {
    setPreset('')
    setSector('all')
    setAssetType('all')
    setOnlyWatchlist(false)
    setPeMax('')
    setPbMax('')
    setYieldMin('')
    setRevYoyMin('')
    setGrossMarginMin('')
    setRoeMin('')
    setMcapMinDisplay('')
    setDrawdownAtLeast('')
    setChangeMin('')
    setChangeMax('')
    setSortBy('market_cap')
    setSortDir('desc')
    setPage(0)
  }

  const handleSort = (col: string) => {
    if (sortBy === col) {
      setSortDir((d) => (d === 'desc' ? 'asc' : 'desc'))
    } else {
      setSortBy(col)
      setSortDir(col === 'pe' || col === 'pb' || col === 'drawdown_52w' || col === 'symbol' ? 'asc' : 'desc')
    }
    setPage(0)
  }

  const handleStarClick = async (e: React.MouseEvent, row: ScreenerStockItem) => {
    e.stopPropagation()
    const sym = row.symbol.toUpperCase()
    if (togglingSyms[sym]) return
    setTogglingSyms((prev) => ({ ...prev, [sym]: true }))
    const currentlyIn = watchlistSet.has(sym)
    try {
      await onToggleWatchlist({
        symbol: sym,
        name_zh: row.name,
        sector: row.sector,
        category: row.asset_type === 'etf' ? 'wide_grid' : 'core_stock',
        inWatchlist: currentlyIn,
      })
      if (onlyWatchlist) {
        void loadStocks(true)
      }
    } catch {
      // error toast already emitted by parent onToggleWatchlist
    } finally {
      setTogglingSyms((prev) => {
        if (!prev[sym]) return prev
        const next = { ...prev }
        delete next[sym]
        return next
      })
    }
  }

  const totalPages = Math.max(1, Math.ceil(total / PAGE_SIZE))
  const SortIcon = ({ col }: { col: string }) => {
    if (sortBy !== col) return null
    return sortDir === 'asc' ? (
      <ArrowUp className="inline h-3 w-3 text-[#F96A24]" />
    ) : (
      <ArrowDown className="inline h-3 w-3 text-[#F96A24]" />
    )
  }

  const lastRefreshText = meta?.last_refresh
    ? new Date(meta.last_refresh).toLocaleString('zh-TW', {
        month: '2-digit',
        day: '2-digit',
        hour: '2-digit',
        minute: '2-digit',
        hour12: false,
      })
    : '尚未同步'

  return (
    <div className="space-y-3">
      {/* Row 1: Search + Quick Type Pills + Filter Toggle + Cache Refresh */}
      <div className="flex flex-wrap items-center justify-between gap-2">
        <div className="relative min-w-[200px] flex-1 sm:max-w-sm">
          <Search className="pointer-events-none absolute left-3 top-1/2 h-3.5 w-3.5 -translate-y-1/2 text-[#5E6673]" />
          <input
            type="text"
            value={queryText}
            onChange={(e) => setQueryText(e.target.value)}
            placeholder={
              isTw
                ? '搜尋台股代號、中文名稱或產業（如 2330 / 台積 / 半導）'
                : '搜尋美股代號、名稱或產業（如 NVDA / 輝達 / 半導）'
            }
            className="w-full rounded-lg border border-[#2B2F36] bg-[#0E1013] py-1.5 pl-8 pr-7 text-xs text-white placeholder:text-[#5E6673] focus:border-[#F96A24] focus:outline-none"
          />
          {queryText && (
            <button
              type="button"
              onClick={() => setQueryText('')}
              className="absolute right-2 top-1/2 -translate-y-1/2 text-[#848E9C] hover:text-white"
            >
              <X className="h-3.5 w-3.5" />
            </button>
          )}
        </div>

        <div className="flex flex-wrap items-center gap-1.5">
          {(
            [
              ['all', '全部'],
              ['stock', '個股'],
              ['etf', 'ETF'],
            ] as const
          ).map(([k, lbl]) => (
            <button
              key={k}
              type="button"
              onClick={() => {
                setAssetType(k)
                setPage(0)
              }}
              className={`rounded-lg px-2.5 py-1 text-xs font-medium transition ${
                assetType === k
                  ? 'bg-[#2B2F36] font-bold text-white'
                  : 'bg-[#181A20] text-[#848E9C] hover:text-white'
              }`}
            >
              {lbl}
            </button>
          ))}

          <button
            type="button"
            onClick={() => {
              setOnlyWatchlist((v) => !v)
              setPage(0)
            }}
            className={`inline-flex items-center gap-1 rounded-lg px-2.5 py-1 text-xs font-semibold transition ${
              onlyWatchlist
                ? 'border border-amber-400/50 bg-amber-500/20 text-amber-300'
                : 'bg-[#181A20] text-[#848E9C] hover:text-white'
            }`}
          >
            <Star className={`h-3 w-3 ${onlyWatchlist ? 'fill-amber-400 text-amber-400' : ''}`} />
            僅看自選 ({watchlistSymbols.length})
          </button>

          <button
            type="button"
            onClick={() => setShowFilters((v) => !v)}
            className={`inline-flex items-center gap-1 rounded-lg border px-2.5 py-1 text-xs font-semibold transition ${
              showFilters || activeFilterCount > 0
                ? 'border-[#F96A24]/60 bg-[#F96A24]/15 text-[#F96A24]'
                : 'border-[#2B2F36] bg-[#181A20] text-[#EAECEF] hover:bg-[#22252C]'
            }`}
          >
            <Filter className="h-3 w-3" />
            財報條件{activeFilterCount > 0 ? ` (${activeFilterCount})` : ''}
          </button>

          <button
            type="button"
            disabled={refreshingBtn || Boolean(meta?.refreshing)}
            onClick={handleRefreshCache}
            title={`快取共 ${meta?.count ?? 0} 檔 · 上次更新：${lastRefreshText}`}
            className="inline-flex items-center gap-1 rounded-lg border border-[#2B2F36] bg-[#181A20] px-2.5 py-1 text-xs font-medium text-[#B7BDC6] hover:bg-[#22252C] hover:text-white disabled:opacity-60"
          >
            <RefreshCw className={`h-3 w-3 ${refreshingBtn || meta?.refreshing ? 'animate-spin text-[#F96A24]' : ''}`} />
            {meta?.refreshing ? '更新中...' : '更新財報'}
          </button>
        </div>
      </div>

      {/* Row 2: One-Click Strategy Presets */}
      <div className="flex flex-wrap items-center gap-1.5">
        <span className="inline-flex items-center gap-1 text-[11px] font-semibold text-[#848E9C]">
          <Sparkles className="h-3 w-3 text-[#F96A24]" />
          快速選股：
        </span>
        <button
          type="button"
          onClick={() => {
            setPreset('')
            setPage(0)
          }}
          className={`rounded-full px-2.5 py-0.5 text-[11px] font-medium transition ${
            preset === ''
              ? 'bg-[#F96A24] font-bold text-white'
              : 'bg-[#1B1D22] text-[#B7BDC6] hover:bg-[#252830] hover:text-white'
          }`}
        >
          全部
        </button>
        {presets.map((p) => (
          <button
            key={p.id}
            type="button"
            title={p.description}
            onClick={() => {
              setPreset((cur) => (cur === p.id ? '' : p.id))
              setPage(0)
            }}
            className={`rounded-full px-2.5 py-0.5 text-[11px] font-medium transition ${
              preset === p.id
                ? 'bg-[#F96A24] font-bold text-white'
                : 'bg-[#1B1D22] text-[#B7BDC6] hover:bg-[#252830] hover:text-white'
            }`}
          >
            {p.label}
          </button>
        ))}
        {(preset || sector !== 'all' || activeFilterCount > 0 || onlyWatchlist || assetType !== 'all') && (
          <button
            type="button"
            onClick={handleClearFilters}
            className="ml-auto inline-flex items-center gap-1 rounded-full px-2 py-0.5 text-[11px] text-[#848E9C] hover:text-white"
          >
            <RotateCcw className="h-3 w-3" />
            重設
          </button>
        )}
      </div>

      {/* Row 3: Industry / Sector Chips */}
      {sectors.length > 0 && (
        <div className="flex items-center gap-1.5 overflow-x-auto pb-1">
          <button
            type="button"
            onClick={() => {
              setSector('all')
              setPage(0)
            }}
            className={`shrink-0 rounded-full border px-2.5 py-0.5 text-[11px] font-medium transition ${
              sector === 'all'
                ? 'border-[#F96A24]/60 bg-[#F96A24]/15 font-bold text-[#F96A24]'
                : 'border-[#22252C] bg-[#14161B] text-[#848E9C] hover:text-white'
            }`}
          >
            全產業 ({meta?.count ?? total})
          </button>
          {sectors.map((s) => (
            <button
              key={s.sector}
              type="button"
              onClick={() => {
                setSector((cur) => (cur === s.sector ? 'all' : s.sector))
                setPage(0)
              }}
              className={`shrink-0 rounded-full border px-2.5 py-0.5 text-[11px] font-medium transition ${
                sector === s.sector
                  ? 'border-[#F96A24]/60 bg-[#F96A24]/15 font-bold text-[#F96A24]'
                  : 'border-[#22252C] bg-[#14161B] text-[#B7BDC6] hover:border-[#3A3F4B] hover:text-white'
              }`}
            >
              {s.sector} <span className="font-mono-num text-[10px] opacity-75">({s.count})</span>
            </button>
          ))}
        </div>
      )}

      {/* Row 4: Collapsible Financial Filter Panel (All 4 Groups) */}
      {showFilters && (
        <div className="grid grid-cols-1 gap-2.5 rounded-xl border border-[#252830] bg-[#0E1013] p-3 md:grid-cols-3">
          {/* Group 1: Valuation */}
          <div className="space-y-1.5">
            <div className="text-[11px] font-bold text-[#EAECEF]">估值篩選</div>
            <div className="grid grid-cols-3 gap-1.5">
              <label className="text-[10px] text-[#848E9C]">
                PE ≤
                <input
                  type="number"
                  step="any"
                  value={peMax}
                  onChange={(e) => {
                    setPeMax(e.target.value)
                    setPage(0)
                  }}
                  placeholder="20"
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="text-[10px] text-[#848E9C]">
                PB ≤
                <input
                  type="number"
                  step="any"
                  value={pbMax}
                  onChange={(e) => {
                    setPbMax(e.target.value)
                    setPage(0)
                  }}
                  placeholder="3"
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="text-[10px] text-[#848E9C]">
                殖利率 ≥%
                <input
                  type="number"
                  step="any"
                  value={yieldMin}
                  onChange={(e) => {
                    setYieldMin(e.target.value)
                    setPage(0)
                  }}
                  placeholder={isTw ? '4.5' : '2.5'}
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
            </div>
          </div>

          {/* Group 2: Growth & Profitability */}
          <div className="space-y-1.5">
            <div className="text-[11px] font-bold text-[#EAECEF]">成長與獲利</div>
            <div className="grid grid-cols-3 gap-1.5">
              <label className="text-[10px] text-[#848E9C]">
                營收YoY ≥%
                <input
                  type="number"
                  step="any"
                  value={revYoyMin}
                  onChange={(e) => {
                    setRevYoyMin(e.target.value)
                    setPage(0)
                  }}
                  placeholder="15"
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="text-[10px] text-[#848E9C]">
                毛利率 ≥%
                <input
                  type="number"
                  step="any"
                  value={grossMarginMin}
                  onChange={(e) => {
                    setGrossMarginMin(e.target.value)
                    setPage(0)
                  }}
                  placeholder={isTw ? '30' : '45'}
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="text-[10px] text-[#848E9C]">
                ROE ≥%
                <input
                  type="number"
                  step="any"
                  value={roeMin}
                  onChange={(e) => {
                    setRoeMin(e.target.value)
                    setPage(0)
                  }}
                  placeholder="15"
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
            </div>
          </div>

          {/* Group 3: Scale & Technical Position */}
          <div className="space-y-1.5">
            <div className="text-[11px] font-bold text-[#EAECEF]">規模與技術位階</div>
            <div className="grid grid-cols-3 gap-1.5">
              <label className="text-[10px] text-[#848E9C]">
                {isTw ? '市值 ≥(億)' : '市值 ≥($B)'}
                <input
                  type="number"
                  step="any"
                  value={mcapMinDisplay}
                  onChange={(e) => {
                    setMcapMinDisplay(e.target.value)
                    setPage(0)
                  }}
                  placeholder={isTw ? '500' : '50'}
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="text-[10px] text-[#848E9C]">
                52W回檔 ≥%
                <input
                  type="number"
                  step="any"
                  value={drawdownAtLeast}
                  onChange={(e) => {
                    setDrawdownAtLeast(e.target.value)
                    setPage(0)
                  }}
                  placeholder="15"
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="text-[10px] text-[#848E9C]">
                漲跌幅 ≥%
                <input
                  type="number"
                  step="any"
                  value={changeMin}
                  onChange={(e) => {
                    setChangeMin(e.target.value)
                    setPage(0)
                  }}
                  placeholder="-5"
                  className="mt-0.5 w-full rounded border border-[#2B2F36] bg-[#16181D] px-2 py-1 font-mono-num text-xs text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
            </div>
          </div>
        </div>
      )}

      {/* Status Bar */}
      <div className="flex flex-wrap items-center justify-between gap-2 text-[11px] text-[#848E9C]">
        <div>
          符合條件 <span className="font-mono-num font-bold text-white">{total.toLocaleString()}</span> 檔
          {meta && (
            <span className="ml-2 text-[#5E6673]">
              · 市場資料庫 {meta.count.toLocaleString()} 檔 · 更新時間 {lastRefreshText}
            </span>
          )}
          {meta?.last_error && <span className="ml-2 text-amber-400">（{meta.last_error}）</span>}
        </div>
        <div className="text-[10px] text-[#5E6673]">
          點擊 ★ 即跨同市場帳號同步自選，並自動訂閱即時報價
        </div>
      </div>

      {errMsg && (
        <div className="rounded-lg border border-rose-500/40 bg-rose-500/10 px-3 py-2 text-xs text-rose-300">
          {errMsg}
        </div>
      )}

      {/* Results Table */}
      <div className={`overflow-x-auto rounded-xl border border-[#22252C] bg-[#121316] ${compact ? 'max-h-[52vh] overflow-y-auto' : ''}`}>
        <table className="w-full min-w-[760px] border-collapse text-left text-xs">
          <thead className="sticky top-0 z-10 border-b border-[#22252C] bg-[#16181D] text-[11px] text-[#848E9C]">
            <tr>
              <th className="w-10 px-2.5 py-2 text-center">自選</th>
              <th className="cursor-pointer px-2.5 py-2 hover:text-white" onClick={() => handleSort('symbol')}>
                代號／名稱／產業 <SortIcon col="symbol" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('price')}>
                現價 <SortIcon col="price" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('change_pct')}>
                漲跌% <SortIcon col="change_pct" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('drawdown_52w')}>
                52W回檔 <SortIcon col="drawdown_52w" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('pe')}>
                PE <SortIcon col="pe" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('pb')}>
                PB <SortIcon col="pb" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('dividend_yield')}>
                殖利率 <SortIcon col="dividend_yield" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('revenue_yoy')}>
                營收YoY <SortIcon col="revenue_yoy" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('gross_margin')}>
                毛利率 <SortIcon col="gross_margin" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('roe')}>
                ROE <SortIcon col="roe" />
              </th>
              <th className="cursor-pointer px-2 py-2 text-right hover:text-white" onClick={() => handleSort('market_cap')}>
                市值 <SortIcon col="market_cap" />
              </th>
              <th className="px-2.5 py-2 text-right">操作</th>
            </tr>
          </thead>
          <tbody className="divide-y divide-[#1C1F26]">
            {loading && items.length === 0 ? (
              <tr>
                <td colSpan={13} className="py-10 text-center text-xs text-[#848E9C]">
                  載入選股資料庫中...
                </td>
              </tr>
            ) : items.length === 0 ? (
              <tr>
                <td colSpan={13} className="py-10 text-center text-xs text-[#848E9C]">
                  查無符合篩選條件的標的，請放寬財報門檻或點擊「重設」
                </td>
              </tr>
            ) : (
              items.map((row) => {
                const starred = watchlistSet.has(row.symbol.toUpperCase())
                const busyStar = Boolean(togglingSyms[row.symbol.toUpperCase()])
                return (
                  <tr
                    key={`${row.market}:${row.symbol}`}
                    onClick={() => onOpenTrade(row.symbol, 'bot')}
                    className="cursor-pointer transition hover:bg-[#191C23]"
                  >
                    <td className="px-2.5 py-2 text-center" onClick={(e) => e.stopPropagation()}>
                      <button
                        type="button"
                        disabled={busyStar}
                        onClick={(e) => handleStarClick(e, row)}
                        title={starred ? '從自選移除' : '加入自選（同市場跨帳號同步）'}
                        className="inline-flex h-6 w-6 items-center justify-center rounded-md hover:bg-[#252830] disabled:opacity-50"
                      >
                        <Star
                          className={`h-3.5 w-3.5 transition ${
                            starred ? 'fill-amber-400 text-amber-400' : 'text-[#5E6673] hover:text-amber-300'
                          }`}
                        />
                      </button>
                    </td>
                    <td className="px-2.5 py-2">
                      <div className="flex items-center gap-1.5">
                        <span className="font-mono-num font-bold text-white">{row.symbol}</span>
                        <span className="max-w-[130px] truncate text-[#EAECEF]">{row.name}</span>
                        {row.asset_type === 'etf' && (
                          <span className="rounded bg-sky-500/20 px-1 py-0.5 text-[9px] font-bold text-sky-300">
                            ETF
                          </span>
                        )}
                      </div>
                      <div className="mt-0.5 flex items-center gap-1.5 text-[10px] text-[#848E9C]">
                        <span>{row.sector || '未分類'}</span>
                        {row.exchange && <span className="text-[#5E6673]">· {row.exchange}</span>}
                      </div>
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num font-semibold text-white">
                      {row.price != null && row.price > 0 ? fmtPrice(row.price, currency) : '—'}
                    </td>
                    <td
                      className={`px-2 py-2 text-right font-mono-num font-semibold ${
                        row.change_pct == null ? 'text-[#5E6673]' : colors.pnlText(row.change_pct)
                      }`}
                    >
                      {row.change_pct == null ? '—' : fmtSignedPct(row.change_pct)}
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num text-[#F96A24]">
                      {row.drawdown_52w_pct == null ? '—' : `${row.drawdown_52w_pct.toFixed(1)}%`}
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num text-[#EAECEF]">
                      {fmtMetric(row.pe, '', 1)}
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num text-[#B7BDC6]">
                      {fmtMetric(row.pb, '', 2)}
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num text-emerald-300">
                      {fmtMetric(row.dividend_yield_pct, '%', 2)}
                    </td>
                    <td
                      className={`px-2 py-2 text-right font-mono-num ${
                        row.revenue_yoy_pct == null
                          ? 'text-[#5E6673]'
                          : row.revenue_yoy_pct >= 0
                          ? colors.upText
                          : colors.downText
                      }`}
                    >
                      {row.revenue_yoy_pct == null ? '—' : fmtSignedPct(row.revenue_yoy_pct, 1)}
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num text-[#EAECEF]">
                      {fmtMetric(row.gross_margin_pct, '%', 1)}
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num text-[#EAECEF]">
                      {fmtMetric(row.roe_pct, '%', 1)}
                    </td>
                    <td className="px-2 py-2 text-right font-mono-num text-[#B7BDC6]">
                      {fmtMarketCap(row.market_cap_m, isTw)}
                    </td>
                    <td className="px-2.5 py-2 text-right" onClick={(e) => e.stopPropagation()}>
                      <div className="inline-flex items-center gap-1">
                        <button
                          type="button"
                          onClick={() => onOpenTrade(row.symbol, 'bot')}
                          className="rounded bg-[#F96A24]/18 px-2 py-0.5 text-[10px] font-semibold text-[#F96A24] hover:bg-[#F96A24] hover:text-white"
                        >
                          看K線
                        </button>
                        <button
                          type="button"
                          onClick={() => onOpenTrade(row.symbol, 'spot')}
                          className="rounded bg-[#1B1D22] px-2 py-0.5 text-[10px] font-medium text-[#EAECEF] hover:bg-[#2B2F36]"
                        >
                          買賣
                        </button>
                      </div>
                    </td>
                  </tr>
                )
              })
            )}
          </tbody>
        </table>
      </div>

      {/* Pagination */}
      {total > PAGE_SIZE && (
        <div className="flex items-center justify-between text-xs text-[#848E9C]">
          <span className="font-mono-num">
            第 {page + 1} / {totalPages} 頁（顯示 {page * PAGE_SIZE + 1}–{Math.min((page + 1) * PAGE_SIZE, total)} / 共 {total.toLocaleString()} 檔）
          </span>
          <div className="flex items-center gap-1.5">
            <button
              type="button"
              disabled={page === 0}
              onClick={() => setPage((p) => Math.max(0, p - 1))}
              className="inline-flex items-center gap-1 rounded-lg border border-[#2B2F36] bg-[#16181D] px-2.5 py-1 text-xs text-white hover:bg-[#22252C] disabled:opacity-40"
            >
              <ChevronLeft className="h-3.5 w-3.5" />
              上一頁
            </button>
            <button
              type="button"
              disabled={page + 1 >= totalPages}
              onClick={() => setPage((p) => p + 1)}
              className="inline-flex items-center gap-1 rounded-lg border border-[#2B2F36] bg-[#16181D] px-2.5 py-1 text-xs text-white hover:bg-[#22252C] disabled:opacity-40"
            >
              下一頁
              <ChevronRight className="h-3.5 w-3.5" />
            </button>
          </div>
        </div>
      )}
    </div>
  )
}

interface StockScreenerModalProps extends Omit<StockScreenerPanelProps, 'compact'> {
  open: boolean
  onClose: () => void
}

export function StockScreenerModal({ open, onClose, ...props }: StockScreenerModalProps) {
  if (!open) return null
  const isTw = isTwAccount(props.accountId)
  return (
    <div
      className="fixed inset-0 z-50 flex items-center justify-center bg-black/75 p-2 backdrop-blur-sm sm:p-4"
      onClick={onClose}
    >
      <div
        className="flex max-h-[92vh] w-full max-w-6xl flex-col overflow-hidden rounded-2xl border border-[#2B2F36] bg-[#121316] shadow-2xl"
        onClick={(e) => e.stopPropagation()}
      >
        <div className="flex items-center justify-between border-b border-[#22252C] px-4 py-3">
          <div>
            <h2 className="text-sm font-bold text-white sm:text-base">
              {isTw ? '台股全市場選股中心（TWSE + TPEx）' : '美股選股中心（S&P 500 · Nasdaq 100 · ETF）'}
            </h2>
            <p className="text-[11px] text-[#848E9C]">
              依產業分類、估值、成長獲利與技術位階快速挑股；點選 ★ 即可加入同市場跨帳號自選清單
            </p>
          </div>
          <button
            type="button"
            onClick={onClose}
            className="rounded-lg p-1.5 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
          >
            <X className="h-4 w-4" />
          </button>
        </div>
        <div className="overflow-y-auto p-3.5 sm:p-4">
          <StockScreenerPanel
            {...props}
            compact
            onOpenTrade={(sym, mode) => {
              props.onOpenTrade(sym, mode)
              onClose()
            }}
          />
        </div>
      </div>
    </div>
  )
}
