import { useEffect, useMemo, useState } from 'react'
import { Filter, Flame, Plus, Search, Star, Trash2, TrendingUp } from 'lucide-react'
import type { BrokerType, ColorScheme, CurrencyType, WatchlistItem } from '../types'
import { fmtAltMoney, fmtPrice, fmtSignedPct, getMarketColors, isTwAccount } from '../utils/format'
import { StockScreenerPanel } from './StockScreenerPanel'

interface MarketsViewProps {
  accountId: BrokerType
  watchlist: WatchlistItem[]
  fxRate: number
  currency?: CurrencyType
  colorScheme: ColorScheme
  initialTab?: 'watchlist' | 'screener'
  onToggleWatchlist: (item: {
    symbol: string
    name_zh?: string
    sector?: string
    category?: string
    inWatchlist: boolean
  }) => Promise<void>
  onOpenTrade: (symbol: string, panelMode: 'bot' | 'spot', customEtfId?: string | null) => void
  onOpenCustomETF?: () => void
  onDeleteCustomETF?: (etfId: string) => Promise<boolean>
  deletingCustomEtfId?: string | null
  onNotify?: (msg: string) => void
}

export function MarketsView({
  accountId,
  watchlist,
  fxRate,
  currency = 'USD',
  colorScheme,
  initialTab = 'watchlist',
  onToggleWatchlist,
  onOpenTrade,
  onOpenCustomETF,
  onDeleteCustomETF,
  deletingCustomEtfId = null,
  onNotify,
}: MarketsViewProps) {
  const colors = getMarketColors(colorScheme)
  const isTw = isTwAccount(accountId)
  const [viewMode, setViewMode] = useState<'watchlist' | 'screener'>(initialTab)
  const [category, setCategory] = useState<'all' | 'custom_etf' | 'wide_grid' | 'core_stock' | 'parking'>('all')
  const [query, setQuery] = useState('')
  const [removingSym, setRemovingSym] = useState<string | null>(null)

  useEffect(() => {
    setViewMode(initialTab)
  }, [initialTab])

  const watchlistSymbols = useMemo(
    () => watchlist.filter((w) => !w.is_custom_etf).map((w) => w.symbol.toUpperCase()),
    [watchlist]
  )

  const isQuoteUnavailable = (w: WatchlistItem) => Boolean(w.quote_unavailable)
  const customEtfCount = watchlist.filter((w) => w.is_custom_etf || w.category === 'custom_etf').length
  const tradeable = watchlist.filter(
    (w) => w.category !== 'parking' && !isQuoteUnavailable(w)
  )
  const topDiscounts = [...tradeable]
    .filter((w) => w.high_52w > 0)
    .sort((a, b) => a.drawdown_pct - b.drawdown_pct)
    .slice(0, 3)
  const topGainers = [...tradeable].sort((a, b) => b.change_pct - a.change_pct).slice(0, 3)
  const coreFocus = watchlist
    .filter((w) =>
      !w.is_custom_etf &&
      (isTw ? ['2330', '0050', '00878'] : ['TSLA', 'SPCX', 'QQQM']).includes(w.symbol)
    )
    .slice(0, 3)

  const filtered = watchlist.filter((w) => {
    if (category !== 'all' && w.category !== category) return false
    if (query.trim()) {
      const q = query.trim().toLowerCase().replace(/^\$/, '')
      return (
        w.symbol.toLowerCase().includes(q) ||
        w.name_zh.toLowerCase().includes(q) ||
        w.theme.toLowerCase().includes(q)
      )
    }
    return true
  })

  return (
    <div className="mx-auto max-w-6xl space-y-4 p-3 sm:p-5">
      <div className="flex flex-wrap items-center justify-between gap-2">
        <div className="flex items-center gap-2">
          <h1 className="text-lg font-bold text-white">行情與選股中心</h1>
          <div className="inline-flex rounded-lg border border-[#22252C] bg-[#121316] p-0.5 text-xs">
            <button
              type="button"
              onClick={() => setViewMode('watchlist')}
              className={`inline-flex items-center gap-1 rounded-md px-3 py-1 font-semibold transition ${
                viewMode === 'watchlist' ? 'bg-[#F96A24] text-white' : 'text-[#848E9C] hover:text-white'
              }`}
            >
              <Star className="h-3.5 w-3.5" />
              我的自選 ({watchlistSymbols.length})
            </button>
            <button
              type="button"
              onClick={() => setViewMode('screener')}
              className={`inline-flex items-center gap-1 rounded-md px-3 py-1 font-semibold transition ${
                viewMode === 'screener' ? 'bg-[#F96A24] text-white' : 'text-[#848E9C] hover:text-white'
              }`}
            >
              <Filter className="h-3.5 w-3.5" />
              {isTw ? '台股選股／財報篩選' : '美股選股／財報篩選'}
            </button>
          </div>
        </div>
        <span className="font-mono-num text-xs text-[#848E9C]">
          參考匯率 1 USD ≈ NT${fxRate.toFixed(2)}
        </span>
      </div>

      {viewMode === 'screener' ? (
        <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4">
          <StockScreenerPanel
            accountId={accountId}
            currency={currency}
            colorScheme={colorScheme}
            watchlistSymbols={watchlistSymbols}
            onToggleWatchlist={onToggleWatchlist}
            onOpenTrade={(sym, mode) => onOpenTrade(sym, mode, null)}
            onNotify={onNotify}
          />
        </div>
      ) : (
        <>

      {/* Exact Image 3 Top 3 Ranking Cards */}
      <div className="grid grid-cols-1 gap-3 md:grid-cols-3">
        {[
          { title: '深跌折扣榜（52W 回檔）', icon: Flame, iconCls: 'text-[#F96A24]', items: topDiscounts, metric: 'dd' as const },
          { title: '今日強勢榜', icon: TrendingUp, iconCls: 'text-[#00B578]', items: topGainers, metric: 'chg' as const },
          { title: '核心關注池', icon: Star, iconCls: 'text-amber-400', items: coreFocus, metric: 'chg' as const },
        ].map((card) => {
          const Icon = card.icon
          return (
            <div
              key={card.title}
              className="rounded-xl border border-[#22252C] bg-[#121316] p-3.5"
            >
              <div className="mb-3 flex items-center justify-between">
                <span className="flex items-center gap-1.5 text-xs font-bold text-white">
                  <Icon className={`h-4 w-4 ${card.iconCls}`} />
                  {card.title}
                </span>
                <span className="text-[11px] text-[#848E9C]">點擊看盤</span>
              </div>
              <div className="space-y-2.5">
                {card.items.length === 0 ? (
                  <div className="py-4 text-center text-[11px] text-[#5E6673]">
                    尚無即時報價可排行
                  </div>
                ) : (
                  card.items.map((item, idx) => {
                    const noQuote = isQuoteUnavailable(item)
                    const isEtf = Boolean(item.is_custom_etf && item.custom_etf_id)
                    return (
                      <button
                        key={isEtf ? `etf:${item.custom_etf_id}` : `stk:${item.symbol}`}
                        type="button"
                        onClick={() =>
                          onOpenTrade(item.symbol, isEtf ? 'spot' : 'bot', item.custom_etf_id)
                        }
                        className="flex w-full items-center justify-between rounded-lg px-1.5 py-1 text-left transition hover:bg-[#1B1D22]"
                      >
                        <div className="flex items-center gap-2.5">
                          <span className="font-mono-num text-xs text-[#5E6673]">{idx + 1}</span>
                          <div>
                            <span className="font-mono-num text-xs font-bold text-white">
                              {item.symbol}
                            </span>
                            {isEtf && (
                              <span className="ml-1 rounded bg-violet-500/20 px-1 py-0.5 text-[9px] font-bold text-violet-300">
                                自組
                              </span>
                            )}
                            <span className="ml-1.5 max-w-[100px] truncate text-[11px] text-[#848E9C]">
                              {isEtf ? item.name_zh : item.theme.split('·')[0].trim()}
                            </span>
                          </div>
                        </div>
                        <div className="flex items-center gap-3 font-mono-num text-xs">
                          <span className={noQuote ? 'text-amber-300' : 'text-[#EAECEF]'}>
                            {noQuote
                              ? '—'
                              : isEtf
                              ? `NAV ${item.price.toFixed(2)}`
                              : fmtPrice(item.price, currency)}
                          </span>
                          {noQuote ? (
                            <span className="w-16 text-right text-[10px] font-semibold text-amber-300">
                              無報價
                            </span>
                          ) : card.metric === 'dd' ? (
                            <span className="w-16 text-right font-semibold text-[#F96A24]">
                              {item.drawdown_pct.toFixed(1)}%
                            </span>
                          ) : (
                            <span className={`w-16 text-right font-semibold ${colors.pnlText(item.change_pct)}`}>
                              {fmtSignedPct(item.change_pct)}
                            </span>
                          )}
                        </div>
                      </button>
                    )
                  })
                )}
              </div>
            </div>
          )
        })}
      </div>

      {/* Exact Image 3 Main Market Table Card */}
      <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4">
        <div className="mb-4 flex flex-col justify-between gap-3 sm:flex-row sm:items-center">
          <div className="flex flex-wrap items-center gap-1.5">
            {(
              [
                ['all', '全部標的'],
                ['custom_etf', customEtfCount > 0 ? `自組 ETF (${customEtfCount})` : '自組 ETF'],
                ['wide_grid', isTw ? '大盤與高股息 ETF' : '政策與科技 ETF'],
                ['core_stock', '核心個股'],
                ['parking', isTw ? '待機債券 ETF' : '待機短債'],
              ] as const
            ).map(([k, lbl]) => (
              <button
                key={k}
                type="button"
                onClick={() => setCategory(k)}
                className={`rounded-full px-3 py-1 text-xs font-medium transition ${
                  category === k
                    ? 'bg-[#2B2F36] font-bold text-white'
                    : 'text-[#848E9C] hover:text-white'
                }`}
              >
                {lbl}
              </button>
            ))}
          </div>

          <div className="flex items-center gap-2">
            <div className="relative w-full sm:w-56">
              <Search className="pointer-events-none absolute left-3 top-1/2 h-3.5 w-3.5 -translate-y-1/2 text-[#5E6673]" />
              <input
                type="text"
                value={query}
                onChange={(e) => setQuery(e.target.value)}
                placeholder={isTw ? '篩選自選代號或名稱' : '篩選自選代號或名稱'}
                className="w-full rounded-lg border border-[#22252C] bg-[#1B1D22] py-1.5 pl-8 pr-3 text-xs text-white placeholder:text-[#5E6673] focus:border-[#F96A24] focus:outline-none"
              />
            </div>
            {category === 'custom_etf' && onOpenCustomETF && (
              <button
                type="button"
                onClick={onOpenCustomETF}
                className="inline-flex shrink-0 items-center gap-1 rounded-lg bg-violet-600/20 px-3 py-1.5 text-xs font-bold text-violet-300 hover:bg-violet-600 hover:text-white"
              >
                管理 ETF
              </button>
            )}
            <button
              type="button"
              onClick={() => setViewMode('screener')}
              className="inline-flex shrink-0 items-center gap-1 rounded-lg bg-[#F96A24]/18 px-3 py-1.5 text-xs font-bold text-[#F96A24] hover:bg-[#F96A24] hover:text-white"
            >
              <Plus className="h-3.5 w-3.5" />
              新增自選
            </button>
          </div>
        </div>

        {/* Table Header */}
        <div className="grid grid-cols-12 border-b border-[#22252C] pb-2 text-[11px] text-[#848E9C]">
          <div className="col-span-4 sm:col-span-3">標的 / 主題</div>
          <div className="col-span-3 text-right sm:col-span-2">價格 ({currency})</div>
          <div className="hidden text-right sm:col-span-2 sm:block">
            {isTw ? '約當美元 (USD)' : '約當台幣 (TWD)'}
          </div>
          <div className="col-span-2 text-right">距 52W 高點</div>
          <div className="col-span-3 text-right sm:col-span-1">漲跌</div>
          <div className="hidden text-right sm:col-span-2 sm:block">快捷操作</div>
        </div>

        <div className="divide-y divide-[#1C1F26]">
          {filtered.length === 0 ? (
            <div className="flex flex-col items-center justify-center gap-2.5 py-12 text-center text-xs text-[#848E9C]">
              {category === 'custom_etf' && !query.trim() ? (
                <>
                  <div>目前此帳號尚未建立任何自組主題 ETF</div>
                  {onOpenCustomETF && (
                    <button
                      type="button"
                      onClick={onOpenCustomETF}
                      className="rounded-lg bg-violet-600 px-3.5 py-1.5 text-xs font-bold text-white hover:bg-violet-500"
                    >
                      立即建立自組 ETF →
                    </button>
                  )}
                </>
              ) : (
                <div>查無符合「{query.trim() || category}」的市場標的</div>
              )}
            </div>
          ) : (
          filtered.map((item) => {
            const noQuote = isQuoteUnavailable(item)
            const isEtf = Boolean(item.is_custom_etf && item.custom_etf_id)
            return (
            <div
              key={isEtf ? `etf:${item.custom_etf_id}` : `stk:${item.symbol}`}
              onClick={() =>
                onOpenTrade(item.symbol, isEtf ? 'spot' : 'bot', item.custom_etf_id)
              }
              className="grid cursor-pointer grid-cols-12 items-center py-3 transition hover:bg-[#181A20]"
            >
              <div className="col-span-4 sm:col-span-3">
                <div className="flex items-center gap-2">
                  {!isEtf ? (
                    <button
                      type="button"
                      disabled={removingSym === item.symbol}
                      title="從自選清單移除（同市場跨帳號同步）"
                      onClick={async (e) => {
                        e.stopPropagation()
                        setRemovingSym(item.symbol)
                        try {
                          await onToggleWatchlist({ symbol: item.symbol, inWatchlist: true })
                        } finally {
                          setRemovingSym(null)
                        }
                      }}
                      className="flex h-6 w-6 shrink-0 items-center justify-center rounded-md hover:bg-[#252830] disabled:opacity-40"
                    >
                      <Star className="h-3.5 w-3.5 fill-amber-400 text-amber-400" />
                    </button>
                  ) : onDeleteCustomETF && item.custom_etf_id ? (
                    <>
                      <button
                        type="button"
                        disabled={deletingCustomEtfId === item.custom_etf_id}
                        title={`刪除自組 ETF $${item.symbol}`}
                        onClick={(e) => {
                          e.stopPropagation()
                          if (item.custom_etf_id) void onDeleteCustomETF(item.custom_etf_id)
                        }}
                        className="flex h-7 w-7 shrink-0 items-center justify-center rounded-md bg-violet-500/15 text-violet-300 hover:bg-[#F23645]/20 hover:text-[#F23645] disabled:opacity-40 sm:hidden"
                      >
                        <Trash2 className="h-3.5 w-3.5" />
                      </button>
                      <span className="hidden h-7 w-7 shrink-0 items-center justify-center rounded-full bg-violet-500/20 font-mono-num text-[10px] font-bold text-violet-300 sm:flex">
                        {item.symbol.slice(0, 2)}
                      </span>
                    </>
                  ) : (
                    <span className="flex h-7 w-7 shrink-0 items-center justify-center rounded-full bg-violet-500/20 font-mono-num text-[10px] font-bold text-violet-300">
                      {item.symbol.slice(0, 2)}
                    </span>
                  )}
                  <div className="min-w-0">
                    <div className="flex items-center gap-1.5">
                      <span className="font-mono-num text-sm font-bold text-white">
                        {item.symbol}
                      </span>
                      {!isEtf && item.name_zh && item.name_zh !== item.symbol && (
                        <span className="max-w-[90px] truncate text-xs text-[#EAECEF]">
                          {item.name_zh}
                        </span>
                      )}
                      {isEtf && (
                        <span className="rounded bg-violet-500/20 px-1.5 py-0.5 text-[9px] font-bold text-violet-300">
                          自組ETF
                        </span>
                      )}
                    </div>
                    <div className="truncate text-[11px] text-[#848E9C]">
                      {isEtf ? `${item.name_zh} · ${item.theme}` : item.theme}
                    </div>
                  </div>
                </div>
              </div>

              <div className="col-span-3 text-right font-mono-num text-sm font-semibold text-white sm:col-span-2">
                {noQuote ? (
                  <span className="text-amber-300">—</span>
                ) : isEtf ? (
                  <>
                    NAV {item.price.toFixed(2)}
                    <div className="text-[10px] font-normal text-[#848E9C] sm:hidden">
                      基期 100 · {item.constituent_count || 0} 檔
                    </div>
                  </>
                ) : (
                  <>
                    {fmtPrice(item.price, currency)}
                    <div className="text-[10px] font-normal text-[#848E9C] sm:hidden">
                      {fmtAltMoney(item.price, currency, fxRate)}
                    </div>
                  </>
                )}
              </div>

              <div className="hidden text-right font-mono-num text-xs text-[#B7BDC6] sm:col-span-2 sm:block">
                {noQuote
                  ? '—'
                  : isEtf
                  ? `基期 100 · ${item.constituent_count || 0} 檔`
                  : fmtAltMoney(item.price, currency, fxRate)}
              </div>

              <div className="col-span-2 text-right font-mono-num text-xs font-semibold text-[#F96A24]">
                {noQuote || item.high_52w <= 0 ? '—' : `${item.drawdown_pct.toFixed(1)}%`}
              </div>

              <div
                className={`col-span-3 text-right font-mono-num text-xs font-bold sm:col-span-1 ${
                  noQuote ? 'text-amber-300' : colors.pnlText(item.change_pct)
                }`}
              >
                {noQuote ? '無報價' : fmtSignedPct(item.change_pct)}
              </div>

              <div
                className="hidden justify-end gap-1.5 sm:col-span-2 sm:flex"
                onClick={(e) => e.stopPropagation()}
              >
                {isEtf ? (
                  <>
                    <button
                      type="button"
                      onClick={() => onOpenTrade(item.symbol, 'bot', item.custom_etf_id)}
                      className="rounded-md bg-violet-500/20 px-2.5 py-1 text-[11px] font-semibold text-violet-200 hover:bg-violet-500 hover:text-white"
                    >
                      寬網格
                    </button>
                    <button
                      type="button"
                      onClick={() => onOpenTrade(item.symbol, 'spot', item.custom_etf_id)}
                      className="rounded-md bg-[#1B1D22] px-2.5 py-1 text-[11px] font-medium text-[#EAECEF] hover:bg-[#2B2F36]"
                    >
                      買賣
                    </button>
                    {onDeleteCustomETF && item.custom_etf_id && (
                      <button
                        type="button"
                        disabled={deletingCustomEtfId === item.custom_etf_id}
                        title={`刪除自組 ETF $${item.symbol}`}
                        onClick={() => {
                          if (item.custom_etf_id) void onDeleteCustomETF(item.custom_etf_id)
                        }}
                        className="rounded-md bg-[#1B1D22] px-2 py-1 text-[11px] text-[#848E9C] hover:bg-[#F23645]/20 hover:text-[#F23645] disabled:opacity-40"
                      >
                        <Trash2 className="h-3.5 w-3.5" />
                      </button>
                    )}
                  </>
                ) : (
                  <>
                    <button
                      type="button"
                      onClick={() => onOpenTrade(item.symbol, 'bot')}
                      className="rounded-md bg-[#F96A24]/18 px-2.5 py-1 text-[11px] font-semibold text-[#F96A24] hover:bg-[#F96A24] hover:text-white"
                    >
                      寬網格
                    </button>
                    <button
                      type="button"
                      onClick={() => onOpenTrade(item.symbol, 'spot')}
                      className="rounded-md bg-[#1B1D22] px-2.5 py-1 text-[11px] font-medium text-[#EAECEF] hover:bg-[#2B2F36]"
                    >
                      買賣
                    </button>
                  </>
                )}
              </div>
            </div>
            )
          })
          )}
        </div>
      </div>
        </>
      )}
    </div>
  )
}
