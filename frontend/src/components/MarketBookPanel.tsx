import { useCallback, useEffect, useMemo, useRef, useState, type ReactNode } from 'react'
import { ArrowDownRight, ArrowUpRight, RefreshCw } from 'lucide-react'
import { api } from '../api'
import type {
  BrokerType,
  ColorScheme,
  CurrencyType,
  OrderBookSnapshot,
} from '../types'
import { fmtAltMoney, fmtPrice, getMarketColors } from '../utils/format'

export type MarketBookTab = 'book' | 'trades' | 'grid'

interface MarketBookPanelProps {
  symbol: string
  accountId: BrokerType
  isTw: boolean
  currency: CurrencyType
  fxRate: number
  currentPrice: number
  priceReady: boolean
  changePct: number
  colorScheme: ColorScheme
  liveOrderBooks?: Record<string, OrderBookSnapshot>
  activeBookFocus?: Record<string, { symbol: string; lot: 'common' | 'odd' }>
  wsConnected?: boolean
  isSimulatedOverride?: boolean
  isMarketOpen?: boolean
  onBookFocusReclaimed?: (streamKey: string, normSym: string, lot: 'common' | 'odd') => void
  hasGridPreview: boolean
  gridDepthNode: ReactNode
  onSelectPrice?: (price: number, side?: 'BUY' | 'SELL') => void
}

function streamKeyForAccount(acct: BrokerType): string | null {
  if (acct === 'shioaji_live') return 'US:live'
  if (acct === 'shioaji_sim') return 'US:sim'
  if (acct === 'shioaji_tw_live') return 'TW:live'
  if (acct === 'shioaji_tw_sim') return 'TW:sim'
  return null
}

function normalizeSymbolForMarket(sym: string, isTw: boolean): string {
  const s = sym.trim().toUpperCase()
  if (isTw) {
    if (s.endsWith('.TWO')) return s.slice(0, -4)
    if (s.endsWith('.TW')) return s.slice(0, -3)
  }
  return s
}

function fmtVol(v: number): string {
  if (!Number.isFinite(v) || v <= 0) return '0'
  if (v >= 1_000_000) return `${(v / 1_000_000).toFixed(2)}M`
  if (v >= 10_000) return `${(v / 1_000).toFixed(1)}K`
  return v.toLocaleString('en-US')
}

function fmtTradeTime(ts: string): string {
  if (!ts) return '--:--:--'
  const d = new Date(ts)
  if (Number.isNaN(d.getTime())) return ts.slice(11, 19) || '--:--:--'
  return d.toLocaleTimeString('zh-TW', {
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
    hour12: false,
  })
}

function sessionLabel(session?: string): string | null {
  if (!session) return null
  switch (session.toLowerCase()) {
    case 'regular':
      return '盤中'
    case 'pre':
      return '盤前'
    case 'after':
      return '盤後'
    case 'overnight':
      return '夜盤'
    default:
      return null
  }
}

export function MarketBookPanel({
  symbol,
  accountId,
  isTw,
  currency,
  fxRate,
  currentPrice,
  priceReady,
  changePct,
  colorScheme,
  liveOrderBooks = {},
  activeBookFocus = {},
  wsConnected = false,
  isSimulatedOverride = false,
  isMarketOpen = false,
  onBookFocusReclaimed,
  hasGridPreview,
  gridDepthNode,
  onSelectPrice,
}: MarketBookPanelProps) {
  const colors = getMarketColors(colorScheme)
  const normSym = useMemo(() => normalizeSymbolForMarket(symbol, isTw), [symbol, isTw])
  const streamKey = useMemo(() => streamKeyForAccount(accountId), [accountId])
  const isLiveBroker = streamKey !== null
  const [tab, setTab] = useState<MarketBookTab>(hasGridPreview ? 'grid' : 'book')
  const [lot, setLot] = useState<'common' | 'odd'>('common')
  const [book, setBook] = useState<OrderBookSnapshot | null>(null)
  const [loading, setLoading] = useState(false)
  const [nowMs, setNowMs] = useState(() => Date.now())
  const seqRef = useRef(0)
  const prevPreviewRef = useRef(hasGridPreview)

  // Local 5s heartbeat so updated_at staleness transitions honestly even when WS goes silent.
  useEffect(() => {
    const t = setInterval(() => setNowMs(Date.now()), 5_000)
    return () => clearInterval(t)
  }, [])

  // Auto-focus grid depth when entering a grid preview; otherwise respect user tab choice.
  useEffect(() => {
    if (hasGridPreview && !prevPreviewRef.current) {
      setTab('grid')
    }
    prevPreviewRef.current = hasGridPreview
  }, [hasGridPreview])

  // Reset odd-lot toggle when switching to a US account.
  useEffect(() => {
    if (!isTw && lot !== 'common') setLot('common')
  }, [isTw, lot])

  const activeLot: 'common' | 'odd' = isTw ? lot : 'common'
  const onBookFocusReclaimedRef = useRef(onBookFocusReclaimed)
  useEffect(() => {
    onBookFocusReclaimedRef.current = onBookFocusReclaimed
  }, [onBookFocusReclaimed])

  const fetchBook = useCallback(
    async (silent = false) => {
      if (!normSym) return
      const seq = ++seqRef.current
      if (!silent) setLoading(true)
      try {
        const snap = await api.getOrderBook(normSym, activeLot, accountId)
        if (seq === seqRef.current) {
          setBook(snap)
          if (streamKey && snap.live_subscribed) {
            onBookFocusReclaimedRef.current?.(streamKey, normSym, activeLot)
          }
        }
      } catch {
        // keep last snapshot
      } finally {
        if (seq === seqRef.current && !silent) setLoading(false)
      }
    },
    [normSym, activeLot, accountId, streamKey]
  )

  useEffect(() => {
    setBook(null)
    void fetchBook(false)
  }, [fetchBook])

  const currentFocus = streamKey ? activeBookFocus[streamKey] ?? null : null
  const focusLostTo = useMemo(() => {
    if (!streamKey || !currentFocus) return null
    if (currentFocus.symbol === normSym && currentFocus.lot === activeLot) return null
    return currentFocus.symbol === normSym
      ? currentFocus.lot === 'odd'
        ? '零股'
        : '整股'
      : currentFocus.symbol
  }, [streamKey, currentFocus, normSym, activeLot])

  // Gentle 15s fallback refresh when NOT live-subscribed (never auto-steal focus from another tab when focusLostTo!).
  useEffect(() => {
    if (isSimulatedOverride || focusLostTo) return
    if (book?.live_subscribed && wsConnected) return
    const timer = setInterval(() => {
      void fetchBook(true)
    }, 15_000)
    return () => clearInterval(timer)
  }, [book?.live_subscribed, wsConnected, focusLostTo, isSimulatedOverride, fetchBook])

  // Apply real-time WebSocket orderbook push keyed strictly by ${market}:${tier}:${symbol}:${lot} & newer updated_at.
  const liveOrderBook = streamKey ? liveOrderBooks[`${streamKey}:${normSym}:${activeLot}`] ?? null : null
  const effectiveBook = useMemo(() => {
    if (isSimulatedOverride) return null
    if (liveOrderBook && book) {
      const liveTs = liveOrderBook.updated_at ? Date.parse(liveOrderBook.updated_at) : 0
      const restTs = book.updated_at ? Date.parse(book.updated_at) : 0
      return liveTs >= restTs ? liveOrderBook : book
    }
    return liveOrderBook ?? book
  }, [liveOrderBook, book, isSimulatedOverride])

  const bookAgeSec = useMemo(() => {
    const raw = effectiveBook?.updated_at
    if (!raw) return null
    const parsed = Date.parse(raw)
    if (!Number.isFinite(parsed)) return null
    return Math.max(0, Math.floor((nowMs - parsed) / 1000))
  }, [effectiveBook?.updated_at, nowMs])

  const isStaleBook = useMemo(() => {
    if (isSimulatedOverride) return true
    if (!effectiveBook) return true
    if (effectiveBook.source === 'simulated_override') return true
    if (effectiveBook.stale) return true
    if (!effectiveBook.live_subscribed) return true
    if (focusLostTo) return true
    if (isLiveBroker && !wsConnected) return true
    if (isMarketOpen && bookAgeSec !== null && bookAgeSec > 30) return true
    return false
  }, [isSimulatedOverride, effectiveBook, focusLostTo, isLiveBroker, wsConnected, isMarketOpen, bookAgeSec])

  const blockStaleClick = isLiveBroker && isStaleBook

  const asksAsc = effectiveBook?.asks ?? []
  const asksDisplay = useMemo(() => [...asksAsc].reverse(), [asksAsc])
  const bidsDisplay = effectiveBook?.bids ?? []
  const trades = effectiveBook?.trades ?? []

  const maxCum = useMemo(() => {
    let m = 1
    for (const r of asksAsc) if (r.cum_volume > m) m = r.cum_volume
    for (const r of bidsDisplay) if (r.cum_volume > m) m = r.cum_volume
    return m
  }, [asksAsc, bidsDisplay])

  const midPrice =
    priceReady && currentPrice > 0
      ? currentPrice
      : effectiveBook?.last_price && effectiveBook.last_price > 0
      ? effectiveBook.last_price
      : 0

  const sourceBadge = useMemo(() => {
    if (isSimulatedOverride || effectiveBook?.source === 'simulated_override') {
      return { text: '模擬調價（停用實盤盤口）', cls: 'text-purple-300', dot: 'bg-purple-400' }
    }
    if (focusLostTo) {
      return { text: `焦點已切換 (${focusLostTo})`, cls: 'text-amber-300', dot: 'bg-amber-400' }
    }
    const src = effectiveBook?.source || 'unavailable'
    if (isLiveBroker && !wsConnected && effectiveBook?.live_subscribed) {
      return { text: '串流已斷線（舊盤口）', cls: 'text-rose-300', dot: 'bg-rose-400' }
    }
    if (
      effectiveBook?.live_subscribed &&
      wsConnected &&
      asksAsc.length === 0 &&
      bidsDisplay.length === 0 &&
      (src === 'unavailable' || src === 'quote_only')
    ) {
      return { text: isTw ? '等待盤口推播' : '已訂閱 L1', cls: 'text-sky-300', dot: 'bg-sky-400 animate-pulse' }
    }
    if (effectiveBook?.stale || (isMarketOpen && bookAgeSec !== null && bookAgeSec > 30)) {
      return {
        text: effectiveBook?.updated_at ? `延遲／過期 (${fmtTradeTime(effectiveBook.updated_at)})` : '延遲／過期盤口',
        cls: 'text-rose-300',
        dot: 'bg-rose-400',
      }
    }
    if (!effectiveBook?.live_subscribed) {
      if (src === 'snapshot') return { text: '券商快照（非即時）', cls: 'text-amber-300', dot: 'bg-amber-400' }
      if (src === 'shioaji_tw_l2' || src === 'shioaji_us_l1') {
        return { text: '唯讀快取盤口', cls: 'text-amber-300', dot: 'bg-amber-400' }
      }
      return { text: '未連線盤口', cls: 'text-[#848E9C]', dot: 'bg-[#5E6673]' }
    }
    if (src === 'shioaji_tw_l2') {
      return { text: activeLot === 'odd' ? '零股五檔即時' : '五檔即時', cls: 'text-emerald-300', dot: 'bg-emerald-400 animate-pulse' }
    }
    if (src === 'shioaji_us_l1') {
      return { text: '永豐 L1 即時', cls: 'text-emerald-300', dot: 'bg-emerald-400 animate-pulse' }
    }
    if (src === 'snapshot') {
      return { text: '券商快照', cls: 'text-amber-300', dot: 'bg-amber-400' }
    }
    return { text: isTw ? '等待盤口推播' : '已訂閱 L1', cls: 'text-sky-300', dot: 'bg-sky-400 animate-pulse' }
  }, [
    isSimulatedOverride,
    focusLostTo,
    effectiveBook,
    isLiveBroker,
    wsConnected,
    isMarketOpen,
    bookAgeSec,
    activeLot,
    isTw,
    asksAsc.length,
    bidsDisplay.length,
  ])

  const sessText = !isTw ? sessionLabel(effectiveBook?.session) : null
  const qtyUnit = isTw ? (activeLot === 'odd' ? '股' : '張') : '股'

  const sideTotals = useMemo(() => {
    const bv = effectiveBook?.bid_side_total_vol
    const av = effectiveBook?.ask_side_total_vol
    if (typeof bv === 'number' && typeof av === 'number' && bv + av > 0) {
      const outerPct = Math.round((av / (bv + av)) * 100)
      return { outerVol: av, innerVol: bv, outerPct, innerPct: 100 - outerPct }
    }
    return null
  }, [effectiveBook?.bid_side_total_vol, effectiveBook?.ask_side_total_vol])

  return (
    <div className="flex h-full min-h-0 flex-col bg-[#121316]" data-testid="market-book-panel">
      {/* Top 3-Tab Switcher (Pionex style) */}
      <div className="flex shrink-0 items-center justify-between border-b border-[#22252C] px-2 pt-1">
        <div className="flex items-center gap-0.5">
          {(
            [
              ['book', '買賣盤口'],
              ['trades', '即時成交'],
              ['grid', '網格深度'],
            ] as const
          ).map(([id, label]) => (
            <button
              key={id}
              type="button"
              data-testid={`market-book-tab-${id}`}
              onClick={() => setTab(id)}
              className={`relative px-2 py-1.5 text-[11px] font-medium transition ${
                tab === id
                  ? 'text-[#EAECEF] after:absolute after:inset-x-1 after:bottom-0 after:h-[2px] after:bg-[#F0B90B]'
                  : 'text-[#848E9C] hover:text-[#EAECEF]'
              }`}
            >
              {label}
              {id === 'trades' && trades.length > 0 && (
                <span className="ml-1 rounded bg-[#1E2329] px-1 text-[9px] text-[#848E9C]">{trades.length}</span>
              )}
            </button>
          ))}
        </div>
        {tab !== 'grid' && (
          <button
            type="button"
            title="重新整理盤口"
            onClick={() => void fetchBook(false)}
            className="rounded p-1 text-[#848E9C] transition hover:bg-[#1E2329] hover:text-[#EAECEF]"
          >
            <RefreshCw className={`h-3 w-3 ${loading ? 'animate-spin' : ''}`} />
          </button>
        )}
      </div>

      {/* Tab 3: Grid Depth Ladder */}
      {tab === 'grid' && <div className="min-h-0 flex-1 overflow-hidden">{gridDepthNode}</div>}

      {/* Tab 1: Live Order Book */}
      {tab === 'book' && (
        <div className="flex min-h-0 flex-1 flex-col overflow-hidden">
          {/* Sub-header: Source status + TW Common/Odd toggle */}
          <div className="flex shrink-0 items-center justify-between border-b border-[#1E2026] bg-[#14161B] px-2.5 py-1 text-[10px]">
            <div className="flex min-w-0 items-center gap-1.5">
              <span className={`inline-block h-1.5 w-1.5 shrink-0 rounded-full ${sourceBadge.dot}`} />
              <span className={`truncate font-medium ${sourceBadge.cls}`}>{sourceBadge.text}</span>
              {sessText && (
                <span className="shrink-0 rounded bg-[#1E2329] px-1 py-0.5 text-[9px] text-[#B7BDC6]">{sessText}</span>
              )}
              {focusLostTo && (
                <button
                  type="button"
                  data-testid="orderbook-reclaim-focus"
                  onClick={() => void fetchBook(false)}
                  className="shrink-0 rounded bg-amber-500/20 px-1.5 py-0.5 text-[9px] font-semibold text-amber-200 transition hover:bg-amber-500/30"
                >
                  重新鎖定
                </button>
              )}
            </div>
            {isTw ? (
              <div className="inline-flex rounded border border-[#2A2E39] bg-[#121316] p-0.5">
                {(
                  [
                    ['common', '整股'],
                    ['odd', '零股'],
                  ] as const
                ).map(([lv, lb]) => (
                  <button
                    key={lv}
                    type="button"
                    data-testid={`orderbook-lot-${lv}`}
                    onClick={() => setLot(lv)}
                    className={`rounded px-1.5 py-0.5 text-[10px] font-medium transition ${
                      lot === lv ? 'bg-[#2B3139] text-[#EAECEF]' : 'text-[#848E9C] hover:text-[#EAECEF]'
                    }`}
                  >
                    {lb}
                  </button>
                ))}
              </div>
            ) : (
              <span className="text-[9px] text-[#848E9C]">買賣一檔 (BBO)</span>
            )}
          </div>

          {/* Stale / Focus-loss / Override Warning Strip */}
          {isSimulatedOverride ? (
            <div className="shrink-0 border-b border-purple-500/30 bg-purple-500/10 px-2.5 py-1.5 text-[10px] text-purple-200">
              此標的已啟用模擬調價，為避免真實盤口與模擬價混淆，已停用即時盤口顯示。
            </div>
          ) : blockStaleClick ? (
            <div className="flex shrink-0 items-center justify-between gap-1 border-b border-amber-500/30 bg-amber-500/10 px-2.5 py-1 text-[10px] text-amber-200">
              <span className="truncate">
                {focusLostTo
                  ? `其他視窗已切換盤口至 ${focusLostTo}，點擊帶價已暫停`
                  : `盤口非即時或已過期${effectiveBook?.updated_at ? `（${fmtTradeTime(effectiveBook.updated_at)}）` : ''}，已停用一鍵帶價`}
              </span>
              <button
                type="button"
                onClick={() => void fetchBook(false)}
                className="shrink-0 rounded bg-amber-500/25 px-1.5 py-0.5 text-[9px] font-semibold text-amber-100 hover:bg-amber-500/40"
              >
                {focusLostTo ? '重新鎖定' : '重整'}
              </button>
            </div>
          ) : null}

          {/* Column Headers */}
          <div className="grid shrink-0 grid-cols-3 border-b border-[#1E2026] px-2.5 py-1 text-[10px] text-[#848E9C]">
            <span>價格 ({currency})</span>
            <span className="text-right">數量 ({qtyUnit})</span>
            <span className="text-right">累計</span>
          </div>

          {/* Main Book Body */}
          <div className="flex min-h-0 flex-1 flex-col overflow-y-auto">
            {/* Asks (Sell Side, High -> Low) */}
            <div className="space-y-0.5 px-1.5 py-1">
              {asksDisplay.length === 0 ? (
                <div className="py-2 text-center text-[10px] text-[#5E6673]">
                  {loading ? '載入賣盤中…' : '尚無賣盤掛單資料'}
                </div>
              ) : (
                asksDisplay.map((row, idx) => {
                  const pct = Math.min(100, Math.max(4, Math.round((row.cum_volume / maxCum) * 100)))
                  const diff = row.diff_volume ?? 0
                  return (
                    <button
                      key={`ask-${row.price}-${idx}`}
                      type="button"
                      disabled={blockStaleClick}
                      onClick={() => {
                        if (!blockStaleClick) onSelectPrice?.(row.price, 'BUY')
                      }}
                      title={blockStaleClick ? '盤口已過期或非即時，已停用一鍵帶價' : '點擊帶入買進限價'}
                      className={`relative grid w-full grid-cols-3 items-center overflow-hidden rounded px-1.5 py-1 text-left font-mono-num text-[11px] transition ${
                        blockStaleClick ? 'cursor-not-allowed opacity-60' : 'hover:bg-[#1C1F26]'
                      }`}
                    >
                      <div
                        className="pointer-events-none absolute inset-y-0 right-0 bg-[#F23645]/15 transition-all"
                        style={{ width: `${pct}%` }}
                      />
                      <span className="relative z-10 font-semibold text-[#F23645]">
                        {fmtPrice(row.price, currency)}
                      </span>
                      <span className="relative z-10 text-right text-[#EAECEF]">
                        {fmtVol(row.volume)}
                        {diff !== 0 && (
                          <span className={`ml-0.5 text-[9px] ${diff > 0 ? 'text-emerald-400' : 'text-rose-400'}`}>
                            {diff > 0 ? `+${diff}` : diff}
                          </span>
                        )}
                      </span>
                      <span className="relative z-10 text-right text-[#848E9C]">{fmtVol(row.cum_volume)}</span>
                    </button>
                  )
                })
              )}
            </div>

            {/* Center Mid-Price & Spread Bar */}
            <div className="my-0.5 shrink-0 border-y border-[#22252C] bg-[#16181D] px-2.5 py-1.5">
              <div className="flex items-center justify-between gap-2">
                <div className="flex items-center gap-1">
                  {midPrice > 0 ? (
                    <>
                      <span className={`font-mono-num text-sm font-bold ${colors.pnlText(changePct)}`}>
                        {fmtPrice(midPrice, currency)}
                      </span>
                      {changePct >= 0 ? (
                        <ArrowUpRight className={`h-3.5 w-3.5 ${colors.upText}`} />
                      ) : (
                        <ArrowDownRight className={`h-3.5 w-3.5 ${colors.downText}`} />
                      )}
                    </>
                  ) : (
                    <span className="font-mono-num text-sm font-bold text-[#848E9C]">—</span>
                  )}
                </div>
                <div className="text-right font-mono-num text-[10px] text-[#848E9C]">
                  {effectiveBook?.spread !== null && effectiveBook?.spread !== undefined ? (
                    <span>
                      價差 {fmtPrice(effectiveBook.spread, currency)}
                      {effectiveBook.spread_pct !== null && effectiveBook.spread_pct !== undefined
                        ? ` (${effectiveBook.spread_pct.toFixed(2)}%)`
                        : ''}
                    </span>
                  ) : midPrice > 0 ? (
                    <span>≈ {fmtAltMoney(midPrice, currency, fxRate)}</span>
                  ) : (
                    <span>—</span>
                  )}
                </div>
              </div>
            </div>

            {/* Bids (Buy Side, High -> Low) */}
            <div className="space-y-0.5 px-1.5 py-1">
              {bidsDisplay.length === 0 ? (
                <div className="py-2 text-center text-[10px] text-[#5E6673]">
                  {loading ? '載入買盤中…' : '尚無買盤掛單資料'}
                </div>
              ) : (
                bidsDisplay.map((row, idx) => {
                  const pct = Math.min(100, Math.max(4, Math.round((row.cum_volume / maxCum) * 100)))
                  const diff = row.diff_volume ?? 0
                  return (
                    <button
                      key={`bid-${row.price}-${idx}`}
                      type="button"
                      disabled={blockStaleClick}
                      onClick={() => {
                        if (!blockStaleClick) onSelectPrice?.(row.price, 'SELL')
                      }}
                      title={blockStaleClick ? '盤口已過期或非即時，已停用一鍵帶價' : '點擊帶入賣出限價'}
                      className={`relative grid w-full grid-cols-3 items-center overflow-hidden rounded px-1.5 py-1 text-left font-mono-num text-[11px] transition ${
                        blockStaleClick ? 'cursor-not-allowed opacity-60' : 'hover:bg-[#1C1F26]'
                      }`}
                    >
                      <div
                        className="pointer-events-none absolute inset-y-0 right-0 bg-[#00B578]/15 transition-all"
                        style={{ width: `${pct}%` }}
                      />
                      <span className="relative z-10 font-semibold text-[#00B578]">
                        {fmtPrice(row.price, currency)}
                      </span>
                      <span className="relative z-10 text-right text-[#EAECEF]">
                        {fmtVol(row.volume)}
                        {diff !== 0 && (
                          <span className={`ml-0.5 text-[9px] ${diff > 0 ? 'text-emerald-400' : 'text-rose-400'}`}>
                            {diff > 0 ? `+${diff}` : diff}
                          </span>
                        )}
                      </span>
                      <span className="relative z-10 text-right text-[#848E9C]">{fmtVol(row.cum_volume)}</span>
                    </button>
                  )
                })
              )}
            </div>

            {/* Buy / Sell Depth Ratio Bar (Pionex style) */}
            {effectiveBook?.bid_ratio_pct !== null &&
              effectiveBook?.bid_ratio_pct !== undefined &&
              effectiveBook?.ask_ratio_pct !== null &&
              effectiveBook?.ask_ratio_pct !== undefined && (
                <div className="mx-2.5 mt-1 shrink-0 space-y-1">
                  <div className="flex items-center justify-between font-mono-num text-[10px]">
                    <span className="text-[#00B578]">買 {effectiveBook.bid_ratio_pct.toFixed(0)}%</span>
                    <span className="text-[#F23645]">賣 {effectiveBook.ask_ratio_pct.toFixed(0)}%</span>
                  </div>
                  <div className="flex h-1.5 w-full overflow-hidden rounded-full bg-[#1E2329]">
                    <div
                      className="bg-[#00B578] transition-all"
                      style={{ width: `${Math.min(100, Math.max(0, effectiveBook.bid_ratio_pct))}%` }}
                    />
                    <div
                      className="bg-[#F23645] transition-all"
                      style={{ width: `${Math.min(100, Math.max(0, effectiveBook.ask_ratio_pct))}%` }}
                    />
                  </div>
                </div>
              )}

            {/* US L1 Extra Context: Cumulative Outer/Inner Tape Bar + Inline Recent Prints */}
            {!isTw && (
              <div className="mt-2 flex min-h-0 flex-1 flex-col border-t border-[#1E2026] pt-1.5">
                <div className="px-2.5 pb-1 text-[9px] text-[#848E9C]">
                  永豐複委託提供即時 L1 買賣一檔（美股無免費 L2 五檔）
                </div>
                {sideTotals && (
                  <div className="mx-2.5 mb-1.5 space-y-1">
                    <div className="flex items-center justify-between font-mono-num text-[10px]">
                      <span className="text-[#00B578]">
                        外盤 {sideTotals.outerPct}% ({fmtVol(sideTotals.outerVol)})
                      </span>
                      <span className="text-[#F23645]">
                        內盤 {sideTotals.innerPct}% ({fmtVol(sideTotals.innerVol)})
                      </span>
                    </div>
                    <div className="flex h-1 w-full overflow-hidden rounded-full bg-[#1E2329]">
                      <div className="bg-[#00B578]" style={{ width: `${sideTotals.outerPct}%` }} />
                      <div className="bg-[#F23645]" style={{ width: `${sideTotals.innerPct}%` }} />
                    </div>
                  </div>
                )}
                <div className="flex items-center justify-between border-y border-[#1E2026] bg-[#14161B] px-2.5 py-1 text-[10px] text-[#848E9C]">
                  <span>最新即時成交</span>
                  <span>量 (股)</span>
                </div>
                <div className="min-h-0 flex-1 overflow-y-auto px-2 py-0.5">
                  {trades.length === 0 ? (
                    <div className="py-3 text-center text-[10px] text-[#5E6673]">
                      開盤撮合時將自動顯示逐筆成交
                    </div>
                  ) : (
                    trades.slice(0, 12).map((t, idx) => (
                      <button
                        key={`us-t-${t.ts}-${idx}`}
                        type="button"
                        disabled={blockStaleClick}
                        onClick={() => {
                          if (!blockStaleClick) onSelectPrice?.(t.price)
                        }}
                        className={`grid w-full grid-cols-3 rounded px-1 py-0.5 text-left font-mono-num text-[10px] ${
                          blockStaleClick ? 'cursor-not-allowed opacity-60' : 'hover:bg-[#1C1F26]'
                        }`}
                      >
                        <span className="text-[#848E9C]">{fmtTradeTime(t.ts)}</span>
                        <span
                          className={`text-right font-medium ${
                            t.tick_type === 1
                              ? 'text-[#00B578]'
                              : t.tick_type === 2
                              ? 'text-[#F23645]'
                              : 'text-[#EAECEF]'
                          }`}
                        >
                          {fmtPrice(t.price, currency)}
                        </span>
                        <span className="text-right text-[#B7BDC6]">{fmtVol(t.volume)}</span>
                      </button>
                    ))
                  )}
                </div>
              </div>
            )}

            {/* TW Outer/Inner Cumulative Bar when available */}
            {isTw && sideTotals && (
              <div className="mx-2.5 mt-2 shrink-0 border-t border-[#1E2026] pt-1.5">
                <div className="flex items-center justify-between font-mono-num text-[10px]">
                  <span className="text-[#00B578]">外盤 {sideTotals.outerPct}%</span>
                  <span className="text-[#F23645]">內盤 {sideTotals.innerPct}%</span>
                </div>
                <div className="mt-0.5 flex h-1 w-full overflow-hidden rounded-full bg-[#1E2329]">
                  <div className="bg-[#00B578]" style={{ width: `${sideTotals.outerPct}%` }} />
                  <div className="bg-[#F23645]" style={{ width: `${sideTotals.innerPct}%` }} />
                </div>
              </div>
            )}
          </div>
        </div>
      )}

      {/* Tab 2: Recent Real-Time Trades */}
      {tab === 'trades' && (
        <div className="flex min-h-0 flex-1 flex-col overflow-hidden">
          <div className="grid shrink-0 grid-cols-3 border-b border-[#1E2026] bg-[#14161B] px-2.5 py-1 text-[10px] text-[#848E9C]">
            <span>時間</span>
            <span className="text-right">成交價 ({currency})</span>
            <span className="text-right">成交量 ({qtyUnit})</span>
          </div>
          <div className="min-h-0 flex-1 overflow-y-auto px-2 py-1">
            {trades.length === 0 ? (
              <div className="py-8 text-center text-[11px] text-[#5E6673]">
                {effectiveBook?.live_subscribed ? '等待即時逐筆成交推播…' : '目前尚無即時成交紀錄（休市或未連線）'}
              </div>
            ) : (
              trades.map((t, idx) => (
                <button
                  key={`tr-${t.ts}-${idx}`}
                  type="button"
                  disabled={blockStaleClick}
                  onClick={() => {
                    if (!blockStaleClick) onSelectPrice?.(t.price)
                  }}
                  className={`grid w-full grid-cols-3 rounded px-1 py-1 text-left font-mono-num text-[11px] transition ${
                    blockStaleClick ? 'cursor-not-allowed opacity-60' : 'hover:bg-[#1C1F26]'
                  }`}
                >
                  <span className="text-[#848E9C]">{fmtTradeTime(t.ts)}</span>
                  <span
                    className={`text-right font-semibold ${
                      t.tick_type === 1
                        ? 'text-[#00B578]'
                        : t.tick_type === 2
                        ? 'text-[#F23645]'
                        : 'text-[#EAECEF]'
                    }`}
                  >
                    {fmtPrice(t.price, currency)}
                  </span>
                  <span className="text-right text-[#EAECEF]">{fmtVol(t.volume)}</span>
                </button>
              ))
            )}
          </div>
          {sideTotals && (
            <div className="shrink-0 border-t border-[#22252C] bg-[#14161B] px-2.5 py-1.5 font-mono-num text-[10px]">
              <div className="flex items-center justify-between">
                <span className="text-[#00B578]">
                  外盤買 {fmtVol(sideTotals.outerVol)} ({sideTotals.outerPct}%)
                </span>
                <span className="text-[#F23645]">
                  內盤賣 {fmtVol(sideTotals.innerVol)} ({sideTotals.innerPct}%)
                </span>
              </div>
            </div>
          )}
        </div>
      )}
    </div>
  )
}
