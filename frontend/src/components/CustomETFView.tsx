import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import {
  AlertTriangle,
  ArrowUpRight,
  BarChart3,
  Clock,
  Edit3,
  Landmark,
  Layers,
  PieChart,
  Plus,
  RefreshCw,
  ShieldAlert,
  Sparkles,
  Trash2,
  X,
} from 'lucide-react'
import { api, createIdempotencyKey, isDefiniteRejectionError } from '../api'
import { useAppDialog } from './AppDialogProvider'
import { CustomETFChart } from './CustomETFChart'
import { CustomETFTradePanel } from './CustomETFTradePanel'
import type {
  BipartisanETFTheme,
  ColorScheme,
  CustomETFItem,
  DashboardSnapshot,
} from '../types'
import {
  accountCurrency,
  fmtAltMoney,
  fmtMoney,
  fmtPrice,
  fmtSignedMoney,
  fmtSignedPct,
  getMarketColors,
  isTwAccount,
} from '../utils/format'
import { beginCustomEtfDelete, endCustomEtfDelete } from '../utils/liveCustomEtfs'

interface CustomETFManageIntent {
  id: string
  seq: number
  openEditor?: boolean
}

interface CustomETFViewProps {
  dashboard: DashboardSnapshot
  colorScheme: ColorScheme
  manageIntent?: CustomETFManageIntent | null
  onConsumeManageIntent?: () => void
  onEtfDeleted: (etfId: string) => void
  onRefresh: () => Promise<void>
  onOpenTrade: (symbol: string, mode: 'bot' | 'spot', customEtfId?: string | null) => void
  onNotify: (msg: string) => void
}

interface DraftConstituent {
  symbol: string
  name_zh: string
  role: string
  target_weight_pct: string
  held_shares?: number
}

const SYMBOL_INPUT_RE = /^[A-Z0-9][A-Z0-9.-]{0,9}$/
const TW_SYMBOL_INPUT_RE = /^\d{4,6}[A-Z]?$/
const TICKER_INPUT_RE = /^[A-Z0-9][A-Z0-9-]{1,11}$/

export function CustomETFView({
  dashboard,
  colorScheme,
  manageIntent = null,
  onConsumeManageIntent,
  onEtfDeleted,
  onRefresh,
  onOpenTrade,
  onNotify,
}: CustomETFViewProps) {
  const dialog = useAppDialog()
  const colors = getMarketColors(colorScheme)
  const acctId = dashboard.account?.account_id || dashboard.broker.broker_type
  const acctLabel = dashboard.account?.label || dashboard.broker.mode_label || acctId
  const isTw = isTwAccount(acctId)
  const ccy = dashboard.account?.currency || accountCurrency(acctId)
  const killSwitch = dashboard.settings.kill_switch
  const marketSession = dashboard.market_session
  const isOffHours = marketSession ? !marketSession.can_execute_rth_now : false
  const fxRate = dashboard.summary.usd_twd_rate || 32.5
  const freeCash =
    dashboard.summary.free_unencumbered_cash_usd ?? dashboard.summary.available_broker_cash_usd
  const customEtfs = useMemo(() => dashboard.custom_etfs ?? [], [dashboard.custom_etfs])

  // Themes catalog
  const [themes, setThemes] = useState<BipartisanETFTheme[]>([])
  const [loadingThemes, setLoadingThemes] = useState(true)
  const [themesErr, setThemesErr] = useState<string>('')
  const [previewChartTheme, setPreviewChartTheme] = useState<BipartisanETFTheme | null>(null)
  const themeModalBackdropDownRef = useRef<boolean>(false)

  // Active selected ETF (P2-1 & P11 P1-1/P1-2: pendingSelectIdRef only holds a freshly created ID,
  // while `manageIntent` is applied STRICTLY ONCE per unique `seq` so WS/poll refreshes NEVER snap back!)
  const [selectedEtfId, setSelectedEtfId] = useState<string>(manageIntent?.id || '')
  const pendingSelectIdRef = useRef<string | null>(null)
  const appliedManageSeqRef = useRef<number>(0)

  useEffect(() => {
    if (customEtfs.length === 0) {
      if (!pendingSelectIdRef.current) {
        setSelectedEtfId('')
      }
      return
    }
    const pendingId = pendingSelectIdRef.current
    if (pendingId) {
      if (customEtfs.some((e) => e.id === pendingId)) {
        pendingSelectIdRef.current = null
        setSelectedEtfId(pendingId)
      }
      return
    }
    if (!selectedEtfId || !customEtfs.some((e) => e.id === selectedEtfId)) {
      setSelectedEtfId(customEtfs[0].id)
    }
  }, [customEtfs, selectedEtfId])

  const selectedEtf: CustomETFItem | null = useMemo(
    () => customEtfs.find((e) => e.id === selectedEtfId) || null,
    [customEtfs, selectedEtfId]
  )

  // Fetch bipartisan / Taiwan themes (P2-10: surface explicit error + retry button instead of swallowing failures!)
  const loadThemes = useCallback(async () => {
    setLoadingThemes(true)
    setThemesErr('')
    try {
      const list = await api.getCustomETFThemes(acctId)
      setThemes(list)
    } catch (err) {
      setThemesErr((err as Error).message || '載入精選主題庫失敗，請點擊重試')
    } finally {
      setLoadingThemes(false)
    }
  }, [acctId])

  useEffect(() => {
    loadThemes()
  }, [loadThemes])

  // ---------- Create / Edit Modal State ----------
  const [editorOpen, setEditorOpen] = useState(false)
  const [editingEtfId, setEditingEtfId] = useState<string | null>(null)
  const [draftTicker, setDraftTicker] = useState('')
  const [draftName, setDraftName] = useState('')
  const [draftThemeId, setDraftThemeId] = useState('custom')
  const [draftThemeLabel, setDraftThemeLabel] = useState('自訂主題')
  const [draftThesis, setDraftThesis] = useState('')
  const [draftSlippage, setDraftSlippage] = useState('0.5')
  const [draftRows, setDraftRows] = useState<DraftConstituent[]>([])
  const [editorErr, setEditorErr] = useState('')
  const [editorSaving, setEditorSaving] = useState(false)
  const [allowUnverifiedRemoval, setAllowUnverifiedRemoval] = useState(false)
  const createIdemRef = useRef<{ sig: string; key: string } | null>(null)

  const openCreateFromTheme = (theme: BipartisanETFTheme) => {
    // Suggest non-colliding ticker if ticker already exists
    let suggested = theme.suggested_ticker
    if (customEtfs.some((e) => e.ticker.toUpperCase() === suggested.toUpperCase())) {
      for (let i = 2; i <= 9; i++) {
        const cand = `${theme.suggested_ticker.slice(0, 10)}${i}`
        if (!customEtfs.some((e) => e.ticker.toUpperCase() === cand.toUpperCase())) {
          suggested = cand
          break
        }
      }
    }
    setEditingEtfId(null)
    setDraftTicker(suggested)
    setDraftName(theme.name)
    setDraftThemeId(theme.id)
    setDraftThemeLabel(theme.category_badge)
    setDraftThesis(theme.bipartisan_thesis)
    setDraftSlippage('0.5')
    setDraftRows(
      theme.constituents.map((c) => ({
        symbol: c.symbol,
        name_zh: c.name_zh,
        role: c.role,
        target_weight_pct: String(c.target_weight_pct),
        held_shares: 0,
      }))
    )
    setEditorErr('')
    createIdemRef.current = null
    setEditorOpen(true)
  }

  const openCreateBlank = () => {
    setEditingEtfId(null)
    if (isTw) {
      setDraftTicker('MYTWETF')
      setDraftName('我的台股自組核心 ETF')
      setDraftThemeId('custom')
      setDraftThemeLabel('自訂台股主題')
      setDraftThesis('依個人看好的台股權值與高息標的自主配權，單鍵整股＋零股一次送齊買賣與再平衡。')
      setDraftSlippage('0.5')
      setDraftRows([
        { symbol: '2330', name_zh: '台積電', role: '先進製程龍頭', target_weight_pct: '34', held_shares: 0 },
        { symbol: '0050', name_zh: '元大台灣50', role: '台股大盤核心', target_weight_pct: '33', held_shares: 0 },
        { symbol: '00878', name_zh: '國泰永續高股息', role: '現金流核心', target_weight_pct: '33', held_shares: 0 },
      ])
    } else {
      setDraftTicker('MYETF')
      setDraftName('我的美股自組核心 ETF')
      setDraftThemeId('custom')
      setDraftThemeLabel('自訂主題')
      setDraftThesis('依個人看好的美股核心龍頭自組權重，單鍵整股買賣與再平衡。')
      setDraftSlippage('0.5')
      setDraftRows([
        { symbol: 'NVDA', name_zh: '輝達', role: 'AI 算力核心', target_weight_pct: '34', held_shares: 0 },
        { symbol: 'ETN', name_zh: '伊頓', role: '電網變壓器', target_weight_pct: '33', held_shares: 0 },
        { symbol: 'RTX', name_zh: '雷神', role: '防空國防', target_weight_pct: '33', held_shares: 0 },
      ])
    }
    setEditorErr('')
    createIdemRef.current = null
    setEditorOpen(true)
  }

  const openEditEtf = useCallback((etf: CustomETFItem) => {
    setEditingEtfId(etf.id)
    setDraftTicker(etf.ticker)
    setDraftName(etf.name)
    setDraftThemeId(etf.theme_id)
    setDraftThemeLabel(etf.theme_label)
    setDraftThesis(etf.bipartisan_thesis)
    setDraftSlippage(String(etf.slippage_limit_pct ?? 0.5))
    setDraftRows(
      etf.constituents.map((c) => ({
        symbol: c.symbol,
        name_zh: c.name_zh,
        role: c.role,
        target_weight_pct: String(c.target_weight_pct),
        held_shares: c.shares,
      }))
    )
    setEditorErr('')
    setAllowUnverifiedRemoval(false)
    setEditorOpen(true)
  }, [])

  // P11 P1-1 / P1-2 / P3-7: Apply one-shot navigation intent from terminal `"編輯成分股"`,
  // immediately consume it, and open the constituent editor modal directly!
  useEffect(() => {
    if (!manageIntent || manageIntent.seq === appliedManageSeqRef.current) return
    appliedManageSeqRef.current = manageIntent.seq
    const target = customEtfs.find((e) => e.id === manageIntent.id)
    if (target) {
      pendingSelectIdRef.current = null
      setSelectedEtfId(target.id)
      if (manageIntent.openEditor) {
        openEditEtf(target)
      }
    }
    onConsumeManageIntent?.()
  }, [manageIntent, customEtfs, openEditEtf, onConsumeManageIntent])

  const draftWeightSum = useMemo(
    () =>
      draftRows.reduce((acc, r) => {
        const v = Number(r.target_weight_pct)
        return acc + (Number.isFinite(v) ? v : 0)
      }, 0),
    [draftRows]
  )

  const handleEqualizeWeights = () => {
    if (draftRows.length === 0) return
    const n = draftRows.length
    const base = Math.floor((10000 / n)) / 100
    const rem = Number((100 - base * n).toFixed(2))
    setDraftRows((rows) =>
      rows.map((r, idx) => ({
        ...r,
        target_weight_pct: (idx === 0 ? base + rem : base).toFixed(2),
      }))
    )
  }

  const handleSaveEditor = async () => {
    setEditorErr('')
    const cleanTicker = draftTicker.trim().toUpperCase()
    const cleanName = draftName.trim()
    const slip = Number(draftSlippage)
    if (!editingEtfId && !TICKER_INPUT_RE.test(cleanTicker)) {
      setEditorErr(`ETF 代號須為 2–12 碼英數字（如 ${isTw ? 'MYTWETF、TWCORE' : 'USCHIPS、USDEF'}）`)
      return
    }
    if (!cleanName) {
      setEditorErr('請輸入自組 ETF 名稱')
      return
    }
    if (!Number.isFinite(slip) || slip < 0 || slip > 5) {
      setEditorErr('滑價上限須介於 0% ～ 5%')
      return
    }
    if (draftRows.length < 2 || draftRows.length > 12) {
      setEditorErr('自組 ETF 需包含 2 ～ 12 檔成分股')
      return
    }
    const parsedConstituents: {
      symbol: string
      name_zh: string
      role: string
      target_weight_pct: number
    }[] = []
    const seen = new Set<string>()
    for (const r of draftRows) {
      const rawSym = r.symbol.trim().toUpperCase()
      const sym = isTw
        ? rawSym.endsWith('.TWO')
          ? rawSym.slice(0, -4)
          : rawSym.endsWith('.TW')
          ? rawSym.slice(0, -3)
          : rawSym
        : rawSym
      const w = Number(r.target_weight_pct)
      if (isTw) {
        if (!TW_SYMBOL_INPUT_RE.test(sym)) {
          setEditorErr(`台股帳號僅允許台股代號（4–6 碼數字如 2330、0050、00679B）：${r.symbol || '(空白)'}`)
          return
        }
      } else if (!SYMBOL_INPUT_RE.test(sym) || TW_SYMBOL_INPUT_RE.test(sym)) {
        setEditorErr(`無效的美股代號（美股帳號不可輸入台股數字代號）：${r.symbol || '(空白)'}`)
        return
      }
      if (seen.has(sym)) {
        setEditorErr(`成分股代號重複：${sym}`)
        return
      }
      seen.add(sym)
      if (!Number.isFinite(w) || w <= 0 || w > 100) {
        setEditorErr(`${sym} 的目標權重須大於 0% 且不超過 100%`)
        return
      }
      parsedConstituents.push({
        symbol: sym,
        name_zh: r.name_zh.trim(),
        role: r.role.trim(),
        target_weight_pct: Number(w.toFixed(2)),
      })
    }
    const wSum = parsedConstituents.reduce((acc, c) => acc + c.target_weight_pct, 0)
    if (Math.abs(wSum - 100) > 0.1) {
      setEditorErr(`成分股目標權重加總必須等於 100%（目前 ${wSum.toFixed(2)}%）`)
      return
    }

    setEditorSaving(true)
    try {
      if (editingEtfId) {
        await api.updateCustomETF(
          editingEtfId,
          {
            name: cleanName,
            slippage_limit_pct: slip,
            constituents: parsedConstituents,
            allow_unverified_removal: allowUnverifiedRemoval,
          },
          acctId
        )
        setEditorOpen(false)
        setAllowUnverifiedRemoval(false)
        onNotify(`已更新自組 ETF ${cleanTicker} 設定`)
        await onRefresh()
      } else {
        const sig = JSON.stringify({
          acctId,
          cleanTicker,
          cleanName,
          slip,
          parsedConstituents,
        })
        if (!createIdemRef.current || createIdemRef.current.sig !== sig) {
          createIdemRef.current = { sig, key: createIdempotencyKey('etf') }
        }
        const created = await api.createCustomETF(
          {
            ticker: cleanTicker,
            name: cleanName,
            theme_id: draftThemeId,
            theme_label: draftThemeLabel.trim() || '自訂主題',
            bipartisan_thesis: draftThesis.trim(),
            slippage_limit_pct: slip,
            constituents: parsedConstituents,
          },
          acctId,
          createIdemRef.current.key
        )
        createIdemRef.current = null
        setEditorOpen(false)
        // P2-1: Hold pendingSelectIdRef & await refresh FIRST so ticket never snaps back to customEtfs[0]!
        pendingSelectIdRef.current = created.id
        setSelectedEtfId(created.id)
        await onRefresh()
        onNotify(`已建立自組 ETF【$${created.ticker}】${created.name}，現在可直接交易！`)
      }
    } catch (e) {
      if (!editingEtfId && isDefiniteRejectionError(e)) {
        createIdemRef.current = null
      }
      setEditorErr((e as Error).message || '儲存失敗')
    } finally {
      setEditorSaving(false)
    }
  }

  // ---------- Delete ETF ----------
  const [deletingId, setDeletingId] = useState<string | null>(null)
  const deleteInFlightRef = useRef(false)
  const handleDeleteEtf = async (etf: CustomETFItem) => {
    if (deletingId || deleteInFlightRef.current) return
    deleteInFlightRef.current = true
    try {
      await _handleDeleteEtfInner(etf)
    } finally {
      deleteInFlightRef.current = false
    }
  }

  const _handleDeleteEtfInner = async (etf: CustomETFItem) => {
    if (deletingId) return
    if (etf.open_orders_count > 0 || etf.needs_review_count > 0) {
      onNotify(
        `無法刪除 ${etf.ticker}：尚有 ${etf.open_orders_count} 筆在途委託或 ${etf.needs_review_count} 筆待核對委託，請先至歷史委託結案`
      )
      return
    }
    const heldList = etf.constituents.filter((c) => c.shares > 0)
    let transfer = false
    if (heldList.length > 0) {
      const desc = heldList.map((c) => `${c.symbol} ${c.shares}股`).join('、')
      const okTransfer = await dialog.confirm({
        title: '刪除自組 ETF 並轉移持股',
        message:
          `自組 ETF ${etf.ticker} 目前仍持有成分股（${desc}）。\n\n` +
          `按「確認刪除並轉移」將刪除 ETF 並把所有持股與成本自動轉入「手動現股持倉」繼續追蹤；\n` +
          `按「取消」保留 ETF（您可先點「賣出 ETF 100%」清倉）。`,
        confirmText: '確認刪除並轉移',
        tone: 'danger',
      })
      if (!okTransfer) return
      transfer = true
    } else {
      const ok = await dialog.confirm({
        title: '刪除自組 ETF',
        message: `確定刪除自組 ETF「${etf.ticker} ${etf.name}」？`,
        confirmText: '確認刪除',
        tone: 'danger',
      })
      if (!ok) return
    }
    setDeletingId(etf.id)
    // Stop this ETF's chart/preview traffic before the DELETE leaves, not after the next dashboard refresh
    beginCustomEtfDelete(acctId, etf.id)
    let deleted = false
    try {
      await api.deleteCustomETF(etf.id, transfer, acctId)
      deleted = true
      endCustomEtfDelete(acctId, etf.id, true)
      onEtfDeleted(etf.id)
      if (pendingSelectIdRef.current === etf.id) {
        pendingSelectIdRef.current = null
      }
      if (selectedEtfId === etf.id) {
        setSelectedEtfId('')
      }
      if (editingEtfId === etf.id) {
        setEditorOpen(false)
        setEditingEtfId(null)
      }
      onNotify(
        transfer
          ? `已刪除 $${etf.ticker}，持股已安全轉入手動現股持倉`
          : `已刪除自組 ETF $${etf.ticker}`
      )
      await onRefresh()
    } catch (e) {
      onNotify(`刪除失敗：${(e as Error).message}`)
      // A timeout or "not found" may still mean it is gone: re-read the list before allowing requests again
      if (!deleted) await onRefresh()
    } finally {
      if (!deleted) endCustomEtfDelete(acctId, etf.id, false)
      setDeletingId(null)
    }
  }

  const totalEtfMv = useMemo(
    () => customEtfs.reduce((acc, e) => acc + (e.market_value_usd || 0), 0),
    [customEtfs]
  )
  const totalEtfUnreal = useMemo(
    () => customEtfs.reduce((acc, e) => acc + (e.unrealized_pnl_usd || 0), 0),
    [customEtfs]
  )

  return (
    <div className="mx-auto max-w-[1600px] space-y-5 px-3.5 py-4 lg:px-5">
      {/* ========== HEADER & SUMMARY STRIP ========== */}
      <div className="flex flex-wrap items-center justify-between gap-3 rounded-xl border border-[#22252C] bg-[#121316] p-4">
        <div>
          <div className="flex flex-wrap items-center gap-2">
            <div className="flex h-8 w-8 items-center justify-center rounded-lg bg-[#F96A24]/15 text-[#F96A24]">
              <Landmark className="h-4.5 w-4.5" />
            </div>
            <h1 className="text-base font-bold text-white">
              {isTw ? '自組主題 ETF（台股精選核心產業）' : '自組主題 ETF（美國兩黨共識核心產業）'}
            </h1>
            <span className="rounded bg-[#1B1D22] px-2 py-0.5 text-[11px] font-medium text-[#B7BDC6]">
              帳號：{acctLabel}
            </span>
          </div>
          <p className="mt-1.5 text-xs text-[#848E9C]">
            {isTw
              ? '免付 ETF 內扣管理費，挑選台股核心權值與高息龍頭自組專屬權重，像普通股票一樣直接看 K 線並一鍵整股＋零股下單與再平衡。'
              : '免付 ETF 內扣管理費，挑選美國民主／共和兩黨長期國會共識支持的關鍵產業核心龍頭，組成專屬 ETF 並像普通股票一樣直接看 K 線、一鍵整股買賣與權重再平衡。'}
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-3">
          <div className="grid grid-cols-3 gap-2 rounded-lg border border-[#22252C] bg-[#0E1013] px-3 py-2 font-mono-num text-xs">
            <div>
              <div className="text-[10px] text-[#848E9C]">自組 ETF 總市值</div>
              <div className="font-bold text-white">{fmtMoney(totalEtfMv, ccy)}</div>
            </div>
            <div>
              <div className="text-[10px] text-[#848E9C]">未實現損益</div>
              <div className={`font-bold ${totalEtfUnreal >= 0 ? colors.upText : colors.downText}`}>
                {fmtSignedMoney(totalEtfUnreal, ccy)}
              </div>
            </div>
            <div>
              <div className="text-[10px] text-[#848E9C]">
                {isTw ? '自由可用台幣' : '自由可用美元'}
              </div>
              <div className="font-bold text-[#00B578]">{fmtMoney(freeCash, ccy)}</div>
            </div>
          </div>

          <button
            type="button"
            onClick={openCreateBlank}
            className="inline-flex items-center gap-1.5 rounded-lg bg-[#F96A24] px-3.5 py-2 text-xs font-bold text-white shadow hover:bg-[#FF7A38]"
          >
            <Plus className="h-4 w-4" /> 從零自組 ETF
          </button>
        </div>
      </div>

      {/* Safety Warnings */}
      {killSwitch && (
        <div className="flex items-center gap-2 rounded-lg border border-[#F23645]/50 bg-[#2A1014] px-3.5 py-2 text-xs font-semibold text-[#FF8A93]">
          <ShieldAlert className="h-4 w-4 shrink-0" />
          全域急停（Kill Switch）已啟動，已暫時鎖定所有自組 ETF 下單功能。
        </div>
      )}
      {isOffHours && (
        <div className="flex items-center gap-2 rounded-lg border border-amber-500/40 bg-amber-950/35 px-3.5 py-2 text-xs text-amber-200">
          <Clock className="h-4 w-4 shrink-0 text-amber-400" />
          目前為{isTw ? '台股非交易時段' : '非美股正規盤時段'}（{marketSession?.label_zh}），自組 ETF 可直接送出「{isTw ? '預約籃子' : '預約開盤補償籃子'}」，將於{' '}
          <span className="font-mono-num font-bold text-amber-300">
            {marketSession?.next_rth_exec_tw || (isTw ? '下次台股開盤' : '下次美股開盤')}
          </span>{' '}
          {isTw ? '起直接掛各成分股真實 ROD 限價單' : '開盤緩衝後依各成分股開盤價送出限價單'}（買進不高於價格上限、賣出不低於底線；跳空不撤單，掛在上限／底價等回落或反彈，未成交籃子跨日續掛）。
        </div>
      )}

      {/* ========== SECTION A: MY CUSTOM ETFs & DIRECT TRADING DESK ========== */}
      {customEtfs.length > 0 && selectedEtf && (
        <section className="space-y-3">
          {/* ETF Selector Tabs */}
          <div className="flex flex-wrap items-center gap-2">
            {customEtfs.map((etf) => {
              const active = etf.id === selectedEtf.id
              return (
                <button
                  key={etf.id}
                  type="button"
                  onClick={() => setSelectedEtfId(etf.id)}
                  className={`flex items-center gap-2.5 rounded-xl border px-3.5 py-2 text-left transition ${
                    active
                      ? 'border-[#F96A24] bg-[#1B1715]'
                      : 'border-[#22252C] bg-[#121316] hover:border-[#3A3F4B]'
                  }`}
                >
                  <div>
                    <div className="flex items-center gap-1.5">
                      <span className="font-mono-num text-sm font-extrabold text-white">
                        ${etf.ticker}
                      </span>
                      <span className="rounded bg-[#22252C] px-1.5 py-0.5 text-[10px] text-[#B7BDC6]">
                        {etf.constituents.length} 檔
                      </span>
                      {etf.open_orders_count > 0 && (
                        <span
                          className={`rounded px-1.5 py-0.5 font-mono-num text-[10px] font-bold ${
                            etf.needs_review_count > 0
                              ? 'bg-[#F23645]/25 text-[#FF8A93]'
                              : 'bg-amber-500/20 text-amber-300'
                          }`}
                        >
                          {etf.needs_review_count > 0
                            ? `待核對 ${etf.needs_review_count}`
                            : `在途 ${etf.open_orders_count}`}
                        </span>
                      )}
                      {(etf.queued_comps_count ?? 0) > 0 && (
                        <span className="rounded bg-amber-500/20 px-1.5 py-0.5 font-mono-num text-[10px] font-bold text-amber-300">
                          預約 {etf.queued_comps_count}
                        </span>
                      )}
                    </div>
                    <div className="mt-0.5 text-[11px] text-[#848E9C]">{etf.name}</div>
                  </div>
                  <div className="text-right font-mono-num">
                    <div className="flex items-center justify-end gap-1 text-xs font-bold text-white">
                      <span>NAV {etf.virtual_nav.toFixed(2)}</span>
                      {etf.nav_verified === false && (
                        <span
                          title={etf.nav_unverified_reason || '淨值尚未完成報價或拆合股驗證'}
                          className="rounded bg-amber-500/20 px-1 py-0.5 text-[9px] font-bold text-amber-300"
                        >
                          未驗證
                        </span>
                      )}
                    </div>
                    <div
                      className={`text-[11px] font-semibold ${
                        etf.day_change_pct >= 0 ? colors.upText : colors.downText
                      }`}
                    >
                      {fmtSignedPct(etf.day_change_pct)}
                    </div>
                  </div>
                </button>
              )
            })}
          </div>

          {/* 2-Column Direct Trading Desk */}
          <div className="grid grid-cols-1 gap-4 lg:grid-cols-12">
            {/* LEFT: ETF Overview + Constituent Holdings & Drift */}
            <div className="space-y-4 lg:col-span-7">
              <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4">
                <div className="flex flex-wrap items-start justify-between gap-3">
                  <div className="min-w-0 flex-1">
                    <div className="flex flex-wrap items-center gap-2">
                      <span className="font-mono-num text-xl font-extrabold text-white">
                        ${selectedEtf.ticker}
                      </span>
                      <span className="text-sm font-bold text-[#EAECEF]">{selectedEtf.name}</span>
                      <span className="rounded-full bg-[#F96A24]/15 px-2.5 py-0.5 text-[11px] font-semibold text-[#F96A24]">
                        {selectedEtf.theme_label}
                      </span>
                    </div>
                    {selectedEtf.bipartisan_thesis && (
                      <p className="mt-1.5 text-xs leading-relaxed text-[#848E9C]">
                        {selectedEtf.bipartisan_thesis}
                      </p>
                    )}
                  </div>

                  <div className="flex shrink-0 flex-wrap items-center gap-1.5">
                    <button
                      type="button"
                      onClick={() => onOpenTrade(selectedEtf.ticker, 'spot', selectedEtf.id)}
                      className="inline-flex items-center gap-1 rounded-lg bg-violet-600 px-2.5 py-1.5 text-[11px] font-bold text-white hover:bg-violet-500"
                    >
                      <ArrowUpRight className="h-3.5 w-3.5" /> 終端看K線 / 下單
                    </button>
                    <button
                      type="button"
                      onClick={() => onOpenTrade(selectedEtf.ticker, 'bot', selectedEtf.id)}
                      className="inline-flex items-center gap-1 rounded-lg bg-[#F96A24]/18 px-2.5 py-1.5 text-[11px] font-bold text-[#F96A24] hover:bg-[#F96A24] hover:text-white"
                    >
                      開網格機器人
                    </button>
                    <button
                      type="button"
                      onClick={() => openEditEtf(selectedEtf)}
                      className="inline-flex items-center gap-1 rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-2.5 py-1.5 text-[11px] font-semibold text-[#EAECEF] hover:border-[#F96A24]"
                    >
                      <Edit3 className="h-3.5 w-3.5" /> 編輯成分/權重
                    </button>
                    <button
                      type="button"
                      disabled={deletingId === selectedEtf.id}
                      onClick={() => handleDeleteEtf(selectedEtf)}
                      className="inline-flex items-center gap-1 rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-2.5 py-1.5 text-[11px] font-semibold text-[#848E9C] hover:border-[#F23645] hover:text-[#F23645] disabled:opacity-40"
                    >
                      <Trash2 className="h-3.5 w-3.5" /> 刪除
                    </button>
                  </div>
                </div>

                {/* Key Metrics Grid */}
                <div className="mt-4 grid grid-cols-2 gap-2.5 sm:grid-cols-4">
                  <div className="rounded-lg border border-[#22252C] bg-[#0E1013] p-2.5">
                    <div className="flex items-center justify-between gap-1 text-[10px] text-[#848E9C]">
                      <span>虛擬淨值 (基準 100)</span>
                      {selectedEtf.nav_verified === false && (
                        <span
                          title={selectedEtf.nav_unverified_reason || '淨值尚未完成報價或拆合股驗證'}
                          className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[9px] font-bold text-amber-300"
                        >
                          未驗證
                        </span>
                      )}
                    </div>
                    <div className="mt-0.5 font-mono-num text-base font-bold text-white">
                      {selectedEtf.virtual_nav.toFixed(2)}
                    </div>
                    <div
                      className={`font-mono-num text-[11px] ${
                        selectedEtf.nav_return_pct >= 0 ? colors.upText : colors.downText
                      }`}
                    >
                      {selectedEtf.nav_verified === false
                        ? '暫維持基準（待驗證）'
                        : `成立以來 ${fmtSignedPct(selectedEtf.nav_return_pct)}`}
                    </div>
                  </div>

                  <div className="rounded-lg border border-[#22252C] bg-[#0E1013] p-2.5">
                    <div className="text-[10px] text-[#848E9C]">目前持倉市值</div>
                    <div className="mt-0.5 font-mono-num text-base font-bold text-white">
                      {fmtMoney(selectedEtf.market_value_usd, ccy)}
                    </div>
                    <div className="font-mono-num text-[11px] text-[#848E9C]">
                      ≈ {fmtAltMoney(selectedEtf.market_value_usd, ccy, fxRate)}
                    </div>
                  </div>

                  <div className="rounded-lg border border-[#22252C] bg-[#0E1013] p-2.5">
                    <div className="text-[10px] text-[#848E9C]">未實現損益</div>
                    <div
                      className={`mt-0.5 font-mono-num text-base font-bold ${
                        selectedEtf.unrealized_pnl_usd >= 0 ? colors.upText : colors.downText
                      }`}
                    >
                      {fmtSignedMoney(selectedEtf.unrealized_pnl_usd, ccy)}
                    </div>
                    <div
                      className={`font-mono-num text-[11px] ${
                        selectedEtf.unrealized_pnl_pct >= 0 ? colors.upText : colors.downText
                      }`}
                    >
                      {fmtSignedPct(selectedEtf.unrealized_pnl_pct)}
                    </div>
                  </div>

                  <div className="rounded-lg border border-[#22252C] bg-[#0E1013] p-2.5">
                    <div className="text-[10px] text-[#848E9C]">最大權重偏離 / 已實現</div>
                    <div className="mt-0.5 font-mono-num text-base font-bold text-white">
                      ±{selectedEtf.max_abs_drift_pct.toFixed(1)}%
                    </div>
                    <div className="font-mono-num text-[11px] text-[#848E9C]">
                      已實現 {fmtSignedMoney(selectedEtf.realized_pnl_usd, ccy)}
                    </div>
                  </div>
                </div>
              </div>

              {/* Interactive Composite ETF & Constituent K-Line Chart */}
              <CustomETFChart
                etf={selectedEtf}
                accountId={acctId}
                colorScheme={colorScheme}
                height={330}
                refreshToken={`${selectedEtf.updated_at}:${selectedEtf.total_shares}:${selectedEtf.constituents
                  .map((c) => (c.is_simulated_override ? `${c.symbol}=${c.current_price}` : ''))
                  .join(',')}`}
              />

              {/* Constituent Holdings & Weight Drift Table */}
              <div className="rounded-xl border border-[#22252C] bg-[#121316] p-4">
                <div className="mb-3 flex items-center justify-between">
                  <div className="flex items-center gap-2 text-xs font-bold text-white">
                    <PieChart className="h-4 w-4 text-[#F96A24]" />
                    成分股持倉與目標權重偏離明細
                  </div>
                  <span className="text-[11px] text-[#848E9C]">
                    點擊代號可跳轉交易終端看 K 線
                  </span>
                </div>

                <div className="overflow-x-auto">
                  <table className="w-full min-w-[620px] text-left text-xs">
                    <thead>
                      <tr className="border-b border-[#22252C] text-[10px] text-[#848E9C]">
                        <th className="pb-2 font-medium">成分股</th>
                        <th className="pb-2 text-right font-medium">現價 / 漲跌</th>
                        <th className="pb-2 text-right font-medium">持股 / 均價</th>
                        <th className="pb-2 text-right font-medium">市值 / 損益</th>
                        <th className="pb-2 text-right font-medium">目標 → 實際權重</th>
                      </tr>
                    </thead>
                    <tbody className="divide-y divide-[#1D2027]">
                      {selectedEtf.constituents.map((c) => {
                        const driftAbs = Math.abs(c.drift_pct)
                        return (
                          <tr key={c.symbol} className="hover:bg-[#16181D]">
                            <td className="py-2.5 pr-2">
                              <button
                                type="button"
                                onClick={() => onOpenTrade(c.symbol, 'spot')}
                                className="group text-left"
                              >
                                <div className="flex items-center gap-1.5">
                                  <span className="font-mono-num font-bold text-white group-hover:text-[#F96A24]">
                                    {c.symbol}
                                  </span>
                                  {c.name_zh && (
                                    <span className="text-[11px] text-[#B7BDC6]">{c.name_zh}</span>
                                  )}
                                </div>
                                {c.role && (
                                  <div className="text-[10px] text-[#848E9C]">{c.role}</div>
                                )}
                              </button>
                            </td>
                            <td className="py-2.5 text-right font-mono-num">
                              <div className="font-semibold text-white">
                                {c.current_price != null ? fmtPrice(c.current_price, ccy) : '—'}
                              </div>
                              <div
                                className={`text-[10px] ${
                                  c.change_pct == null
                                    ? 'text-amber-300'
                                    : c.change_pct >= 0
                                    ? colors.upText
                                    : colors.downText
                                }`}
                              >
                                {c.change_pct != null ? fmtSignedPct(c.change_pct) : '無報價'}
                              </div>
                            </td>
                            <td className="py-2.5 text-right font-mono-num">
                              <div className="font-semibold text-white">{c.shares} 股</div>
                              <div className="text-[10px] text-[#848E9C]">
                                {c.shares > 0 ? `均 ${fmtPrice(c.avg_cost, ccy)}` : '未建倉'}
                              </div>
                            </td>
                            <td className="py-2.5 text-right font-mono-num">
                              <div className="font-semibold text-white">
                                {fmtMoney(c.market_value_usd, ccy)}
                              </div>
                              <div
                                className={`text-[10px] ${
                                  c.unrealized_pnl_usd >= 0 ? colors.upText : colors.downText
                                }`}
                              >
                                {c.shares > 0
                                  ? `${fmtSignedMoney(c.unrealized_pnl_usd, ccy)} (${fmtSignedPct(
                                      c.unrealized_pnl_pct
                                    )})`
                                  : '--'}
                              </div>
                            </td>
                            <td className="py-2.5 pl-2 text-right font-mono-num">
                              <div className="flex items-center justify-end gap-1.5">
                                <span className="text-[#848E9C]">
                                  {c.target_weight_pct.toFixed(1)}%
                                </span>
                                <span className="text-[#5E6673]">→</span>
                                <span className="font-bold text-white">
                                  {c.actual_weight_pct.toFixed(1)}%
                                </span>
                              </div>
                              {selectedEtf.market_value_usd > 0 && (
                                <div
                                  className={`text-[10px] ${
                                    driftAbs >= 5
                                      ? 'font-semibold text-amber-300'
                                      : 'text-[#848E9C]'
                                  }`}
                                >
                                  偏離 {c.drift_pct >= 0 ? '+' : ''}
                                  {c.drift_pct.toFixed(1)}%
                                </div>
                              )}
                            </td>
                          </tr>
                        )
                      })}
                    </tbody>
                  </table>
                </div>
              </div>
            </div>

            {/* RIGHT: Shared Direct Custom ETF Order Ticket */}
            <div className="space-y-3 lg:col-span-5">
              <CustomETFTradePanel
                etf={selectedEtf}
                dashboard={dashboard}
                colorScheme={colorScheme}
                variant="card"
                showMainAccountFooter={false}
                onRefresh={onRefresh}
                onNotify={onNotify}
              />
            </div>
          </div>
        </section>
      )}

      {/* ========== SECTION B: US BIPARTISAN CONSENSUS THEME GALLERY ========== */}
      <section className="space-y-3">
        <div className="flex flex-wrap items-center justify-between gap-2">
          <div className="flex items-center gap-2">
            <Sparkles className="h-4 w-4 text-[#F96A24]" />
            <h2 className="text-sm font-bold text-white">
              {isTw
                ? '台股核心主題精選範本（點選套用，可自由調整成分股與權重）'
                : '美國兩黨共識精選主題（點選套用，可自由調整成分股與權重）'}
            </h2>
          </div>
          {loadingThemes && (
            <span className="inline-flex items-center gap-1 text-xs text-[#848E9C]">
              <RefreshCw className="h-3.5 w-3.5 animate-spin" /> 載入主題報價...
            </span>
          )}
        </div>

        {themesErr && (
          <div className="flex flex-wrap items-center justify-between gap-2 rounded-xl border border-amber-500/40 bg-amber-950/30 px-4 py-3 text-xs text-amber-200">
            <span className="flex items-center gap-2">
              <AlertTriangle className="h-4 w-4 shrink-0 text-amber-400" />
              {themesErr}
            </span>
            <button
              type="button"
              onClick={loadThemes}
              className="inline-flex items-center gap-1 rounded-lg bg-[#F96A24] px-3 py-1.5 text-xs font-bold text-white hover:bg-[#FF7A38]"
            >
              <RefreshCw className="h-3.5 w-3.5" /> 重新載入主題
            </button>
          </div>
        )}

        <div className="grid grid-cols-1 gap-3.5 md:grid-cols-2 xl:grid-cols-3">
          {themes.map((theme) => {
            const chg = theme.day_change_pct ?? 0
            return (
              <div
                key={theme.id}
                className="flex flex-col justify-between rounded-xl border border-[#22252C] bg-[#121316] p-4 transition hover:border-[#F96A24]/60"
              >
                <div>
                  <div className="flex items-start justify-between gap-2">
                    <div>
                      <div className="flex flex-wrap items-center gap-1.5">
                        <span className="font-mono-num text-sm font-extrabold text-white">
                          ${theme.suggested_ticker}
                        </span>
                        <span className="rounded-full bg-[#F96A24]/15 px-2 py-0.5 text-[10px] font-semibold text-[#F96A24]">
                          {theme.category_badge}
                        </span>
                      </div>
                      <h3 className="mt-1 text-sm font-bold text-[#EAECEF]">{theme.name}</h3>
                    </div>
                    <div
                      className={`shrink-0 rounded-md bg-[#1B1D22] px-2 py-1 font-mono-num text-xs font-bold ${
                        chg >= 0 ? colors.upText : colors.downText
                      }`}
                    >
                      {fmtSignedPct(chg)}
                    </div>
                  </div>

                  <p className="mt-2 text-[11px] leading-relaxed text-[#848E9C]">
                    {theme.bipartisan_thesis}
                  </p>

                  {/* Core Constituents Chips */}
                  <div className="mt-3 flex flex-wrap gap-1.5">
                    {theme.constituents.map((c) => (
                      <div
                        key={c.symbol}
                        className="inline-flex items-center gap-1 rounded-md border border-[#22252C] bg-[#16181D] px-2 py-1 text-[11px]"
                        title={`${c.name_zh}｜${c.role}`}
                      >
                        <span className="font-mono-num font-bold text-white">{c.symbol}</span>
                        <span className="text-[#848E9C]">{c.name_zh}</span>
                        <span className="font-mono-num font-semibold text-[#F96A24]">
                          {c.target_weight_pct}%
                        </span>
                      </div>
                    ))}
                  </div>
                </div>

                <div className="mt-4 flex flex-wrap items-center justify-between gap-2 border-t border-[#1E2128] pt-3">
                  <span className="text-[11px] text-[#848E9C]">
                    <Layers className="mr-1 inline h-3.5 w-3.5 text-[#F96A24]" />
                    {theme.constituents.length} 檔核心龍頭
                    {theme.recommended_min_budget_usd
                      ? ` · 建議 ${fmtMoney(theme.recommended_min_budget_usd, ccy, 0)}+`
                      : ''}
                  </span>
                  <div className="flex items-center gap-1.5">
                    <button
                      type="button"
                      onClick={() => setPreviewChartTheme(theme)}
                      className="inline-flex items-center gap-1 rounded-lg border border-[#2B2F36] bg-[#16181D] px-2.5 py-1.5 text-xs font-semibold text-[#EAECEF] transition hover:border-[#F96A24] hover:text-[#F96A24]"
                    >
                      <BarChart3 className="h-3.5 w-3.5" /> K 線
                    </button>
                    <button
                      type="button"
                      onClick={() => openCreateFromTheme(theme)}
                      className="inline-flex items-center gap-1 rounded-lg bg-[#22252C] px-3 py-1.5 text-xs font-bold text-white transition hover:bg-[#F96A24]"
                    >
                      <Plus className="h-3.5 w-3.5" /> 套用主題建立 ETF
                    </button>
                  </div>
                </div>
              </div>
            )
          })}
        </div>
      </section>

      {/* ========== THEME HISTORICAL K-LINE PREVIEW MODAL ========== */}
      {previewChartTheme && (
        <div
          className="fixed inset-0 z-50 flex items-center justify-center bg-black/75 p-3 backdrop-blur-xs"
          onMouseDown={(e) => {
            themeModalBackdropDownRef.current = e.target === e.currentTarget
          }}
          onClick={(e) => {
            if (themeModalBackdropDownRef.current && e.target === e.currentTarget) {
              setPreviewChartTheme(null)
            }
            themeModalBackdropDownRef.current = false
          }}
        >
          <div
            className="flex max-h-[92vh] w-full max-w-4xl flex-col overflow-hidden rounded-2xl border border-[#2B2F36] bg-[#121316] shadow-2xl"
            onClick={(e) => e.stopPropagation()}
          >
            <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#22252C] px-4 py-3">
              <div>
                <div className="flex flex-wrap items-center gap-2">
                  <span className="font-mono-num text-base font-extrabold text-white">
                    ${previewChartTheme.suggested_ticker}
                  </span>
                  <span className="text-sm font-bold text-[#EAECEF]">
                    {previewChartTheme.name}
                  </span>
                  <span className="rounded-full bg-[#F96A24]/15 px-2 py-0.5 text-[10px] font-semibold text-[#F96A24]">
                    {previewChartTheme.category_badge}
                  </span>
                </div>
                <p className="mt-0.5 text-[11px] text-[#848E9C]">
                  {previewChartTheme.bipartisan_thesis}
                </p>
              </div>
              <button
                type="button"
                onClick={() => setPreviewChartTheme(null)}
                className="rounded-lg p-1 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
              >
                <X className="h-4 w-4" />
              </button>
            </div>

            <div className="flex-1 overflow-y-auto p-4">
              <CustomETFChart
                theme={previewChartTheme}
                accountId={acctId}
                colorScheme={colorScheme}
                height={370}
              />
            </div>

            <div className="flex flex-wrap items-center justify-between gap-2 border-t border-[#22252C] bg-[#0E1013] px-4 py-3">
              <span className="text-[11px] text-[#848E9C]">
                起點標準化為 100.00，實際建倉後可自由增減成分股與微調權重。
              </span>
              <div className="flex items-center gap-2">
                <button
                  type="button"
                  onClick={() => setPreviewChartTheme(null)}
                  className="rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-1.5 text-xs font-semibold text-[#B7BDC6] hover:text-white"
                >
                  關閉
                </button>
                <button
                  type="button"
                  onClick={() => {
                    const t = previewChartTheme
                    setPreviewChartTheme(null)
                    openCreateFromTheme(t)
                  }}
                  className="inline-flex items-center gap-1 rounded-lg bg-[#F96A24] px-3.5 py-1.5 text-xs font-bold text-white hover:bg-[#FF7A38]"
                >
                  <Plus className="h-3.5 w-3.5" /> 套用此主題建立 ETF
                </button>
              </div>
            </div>
          </div>
        </div>
      )}

      {/* ========== CREATE / EDIT CUSTOM ETF MODAL ========== */}
      {editorOpen && (
        <div className="fixed inset-0 z-50 flex items-center justify-center bg-black/75 p-3 backdrop-blur-xs">
          <div className="flex max-h-[90vh] w-full max-w-2xl flex-col rounded-2xl border border-[#2B2F36] bg-[#121316] shadow-2xl">
            <div className="flex items-center justify-between border-b border-[#22252C] px-4 py-3">
              <h3 className="text-sm font-bold text-white">
                {editingEtfId ? `編輯自組 ETF：$${draftTicker}` : '建立自組主題 ETF'}
              </h3>
              <button
                type="button"
                onClick={() => setEditorOpen(false)}
                className="rounded-lg p-1 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
              >
                <X className="h-4 w-4" />
              </button>
            </div>

            <div className="flex-1 space-y-3 overflow-y-auto p-4 text-xs">
              <div className="grid grid-cols-1 gap-3 sm:grid-cols-3">
                <div>
                  <label className="mb-1 block text-[11px] text-[#848E9C]">
                    自訂 ETF 代號 (2–12碼)
                  </label>
                  <input
                    type="text"
                    disabled={Boolean(editingEtfId)}
                    value={draftTicker}
                    onChange={(e) => setDraftTicker(e.target.value.toUpperCase())}
                    placeholder={isTw ? 'MYTWETF' : 'USCHIPS'}
                    className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 font-mono-num text-xs font-bold text-white disabled:opacity-50"
                  />
                </div>
                <div className="sm:col-span-2">
                  <label className="mb-1 block text-[11px] text-[#848E9C]">ETF 名稱</label>
                  <input
                    type="text"
                    value={draftName}
                    onChange={(e) => setDraftName(e.target.value)}
                    placeholder={isTw ? '台股半導體核心 ETF' : '美國晶片自主核心 ETF'}
                    className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 text-xs text-white"
                  />
                </div>
              </div>

              <div className="grid grid-cols-1 gap-3 sm:grid-cols-3">
                <div>
                  <label className="mb-1 block text-[11px] text-[#848E9C]">主題標籤</label>
                  <input
                    type="text"
                    disabled={Boolean(editingEtfId)}
                    value={draftThemeLabel}
                    onChange={(e) => setDraftThemeLabel(e.target.value)}
                    className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 text-xs text-white disabled:opacity-50"
                  />
                </div>
                <div>
                  <label className="mb-1 block text-[11px] text-[#848E9C]">預設滑價上限 (%)</label>
                  <input
                    type="number"
                    min={0}
                    max={5}
                    step={0.1}
                    value={draftSlippage}
                    onChange={(e) => setDraftSlippage(e.target.value)}
                    className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 font-mono-num text-xs text-white"
                  />
                </div>
                <div className="flex items-end">
                  <button
                    type="button"
                    onClick={handleEqualizeWeights}
                    className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] py-2 text-xs font-semibold text-[#EAECEF] hover:border-[#F96A24]"
                  >
                    一鍵平均權重
                  </button>
                </div>
              </div>

              {!editingEtfId && (
                <div>
                  <label className="mb-1 block text-[11px] text-[#848E9C]">
                    {isTw ? '產業核心邏輯 / 選股備註' : '產業核心邏輯 / 兩黨共識備註'}
                  </label>
                  <textarea
                    rows={2}
                    value={draftThesis}
                    onChange={(e) => setDraftThesis(e.target.value)}
                    className="w-full rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-3 py-2 text-xs text-white"
                  />
                </div>
              )}

              {/* Constituents Editor */}
              <div>
                <div className="mb-2 flex items-center justify-between">
                  <span className="font-bold text-white">
                    成分股與目標權重 ({draftRows.length} / 12)
                  </span>
                  <span
                    className={`font-mono-num text-xs font-bold ${
                      Math.abs(draftWeightSum - 100) <= 0.1
                        ? 'text-[#00B578]'
                        : 'text-[#FF7882]'
                    }`}
                  >
                    總權重：{draftWeightSum.toFixed(2)}%（須為 100%）
                  </span>
                </div>

                <div className="space-y-2">
                  {draftRows.map((row, idx) => {
                    const isHeld = (row.held_shares ?? 0) > 0
                    return (
                      <div
                        key={idx}
                        className="grid grid-cols-12 items-center gap-1.5 rounded-lg border border-[#22252C] bg-[#16181D] p-2"
                      >
                        <input
                          type="text"
                          disabled={isHeld}
                          value={row.symbol}
                          onChange={(e) => {
                            const val = e.target.value.toUpperCase()
                            setDraftRows((prev) =>
                              prev.map((item, i) => (i === idx ? { ...item, symbol: val } : item))
                            )
                          }}
                          placeholder={isTw ? '2330' : 'NVDA'}
                          className="col-span-3 rounded border border-[#2B2F36] bg-[#121316] px-2 py-1.5 font-mono-num text-xs font-bold text-white disabled:opacity-50"
                        />
                        <input
                          type="text"
                          value={row.name_zh}
                          onChange={(e) => {
                            const val = e.target.value
                            setDraftRows((prev) =>
                              prev.map((item, i) => (i === idx ? { ...item, name_zh: val } : item))
                            )
                          }}
                          placeholder="中文名(選填)"
                          className="col-span-3 rounded border border-[#2B2F36] bg-[#121316] px-2 py-1.5 text-xs text-white"
                        />
                        <input
                          type="text"
                          value={row.role}
                          onChange={(e) => {
                            const val = e.target.value
                            setDraftRows((prev) =>
                              prev.map((item, i) => (i === idx ? { ...item, role: val } : item))
                            )
                          }}
                          placeholder="核心角色"
                          className="col-span-3 rounded border border-[#2B2F36] bg-[#121316] px-2 py-1.5 text-xs text-white"
                        />
                        <input
                          type="number"
                          min={0.5}
                          max={100}
                          step={0.5}
                          value={row.target_weight_pct}
                          onChange={(e) => {
                            const val = e.target.value
                            setDraftRows((prev) =>
                              prev.map((item, i) =>
                                i === idx ? { ...item, target_weight_pct: val } : item
                              )
                            )
                          }}
                          className="col-span-2 rounded border border-[#2B2F36] bg-[#121316] px-2 py-1.5 text-right font-mono-num text-xs font-bold text-white"
                        />
                        <button
                          type="button"
                          disabled={isHeld || draftRows.length <= 2}
                          title={
                            isHeld
                              ? `尚持有 ${row.held_shares} 股，請先賣出清倉再移除`
                              : '移除成分股'
                          }
                          onClick={() =>
                            setDraftRows((prev) => prev.filter((_, i) => i !== idx))
                          }
                          className="col-span-1 flex items-center justify-center rounded p-1.5 text-[#848E9C] hover:bg-[#22252C] hover:text-[#F23645] disabled:opacity-30"
                        >
                          <Trash2 className="h-3.5 w-3.5" />
                        </button>
                      </div>
                    )
                  })}
                </div>

                {draftRows.length < 12 && (
                  <button
                    type="button"
                    onClick={() =>
                      setDraftRows((prev) => [
                        ...prev,
                        { symbol: '', name_zh: '', role: '', target_weight_pct: '0', held_shares: 0 },
                      ])
                    }
                    className="mt-2 inline-flex items-center gap-1 rounded-lg border border-dashed border-[#3A3F4B] px-3 py-1.5 text-xs font-semibold text-[#B7BDC6] hover:border-[#F96A24] hover:text-white"
                  >
                    <Plus className="h-3.5 w-3.5" /> {isTw ? '新增台股成分股' : '新增美股成分股'}
                  </button>
                )}
              </div>

              {editorErr && (
                <div className="space-y-2 rounded-lg border border-[#F23645]/45 bg-[#2A1014] px-3 py-2 text-xs text-[#FF8A93]">
                  <div>{editorErr}</div>
                  {editingEtfId && editorErr.includes('404') && (
                    <label className="flex cursor-pointer items-center gap-2 rounded bg-[#1A0D10] px-2.5 py-1.5 text-[11px] font-semibold text-amber-200">
                      <input
                        type="checkbox"
                        checked={allowUnverifiedRemoval}
                        onChange={(e) => setAllowUnverifiedRemoval(e.target.checked)}
                        className="h-3.5 w-3.5 accent-[#F96A24]"
                      />
                      <span>確認依最後已知價格移除無資料／下市（404）成分股</span>
                    </label>
                  )}
                </div>
              )}
            </div>

            <div className="flex items-center justify-between gap-2 border-t border-[#22252C] px-4 py-3">
              <div>
                {editingEtfId && (() => {
                  const editingEtf = customEtfs.find((e) => e.id === editingEtfId)
                  if (!editingEtf) return null
                  return (
                    <button
                      type="button"
                      disabled={deletingId === editingEtf.id || editorSaving}
                      onClick={() => void handleDeleteEtf(editingEtf)}
                      className="inline-flex items-center gap-1 rounded-lg border border-[#F23645]/45 bg-[#F23645]/12 px-3 py-2 text-xs font-semibold text-[#FF8A93] hover:bg-[#F23645] hover:text-white disabled:opacity-40"
                    >
                      <Trash2 className="h-3.5 w-3.5" /> 刪除自組 ETF
                    </button>
                  )
                })()}
              </div>
              <div className="flex items-center gap-2">
                <button
                  type="button"
                  onClick={() => setEditorOpen(false)}
                  className="rounded-lg border border-[#2B2F36] bg-[#1B1D22] px-4 py-2 text-xs font-semibold text-[#B7BDC6] hover:text-white"
                >
                  取消
                </button>
                <button
                  type="button"
                  disabled={editorSaving}
                  onClick={handleSaveEditor}
                  className="rounded-lg bg-[#F96A24] px-4 py-2 text-xs font-bold text-white hover:bg-[#FF7A38] disabled:opacity-40"
                >
                  {editorSaving
                    ? '儲存中...'
                    : editingEtfId
                    ? '儲存變更'
                    : '建立自組 ETF'}
                </button>
              </div>
            </div>
          </div>
        </div>
      )}
    </div>
  )
}
