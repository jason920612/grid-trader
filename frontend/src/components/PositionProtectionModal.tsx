import { useEffect, useMemo, useRef, useState } from 'react'
import {
  AlertTriangle,
  CheckCircle2,
  Plus,
  Shield,
  Trash2,
  TrendingDown,
  TrendingUp,
  X,
} from 'lucide-react'
import { api } from '../api'
import type {
  BrokerType,
  ColorScheme,
  CurrencyType,
  ManualPositionItem,
  PositionProtectionExecType,
  PositionProtectionKind,
  PositionProtectionPlan,
  PositionProtectionQtyMode,
  PositionProtectionRule,
  PositionProtectionRuleInput,
} from '../types'
import {
  fmtPrice,
  fmtSignedMoney,
  fmtSignedPct,
  getMarketColors,
  isLiveAccount,
  isTwAccount,
} from '../utils/format'
import { accountShortLabel } from '../utils/marketCopy'
import { useAppDialog } from './AppDialogProvider'

export function summarizeProtectionPlan(plan?: PositionProtectionPlan | null): {
  activeTp: number
  activeSl: number
  triggered: number
  totalActive: number
  badgeText: string | null
} {
  if (!plan || !plan.rules || plan.rules.length === 0) {
    return { activeTp: 0, activeSl: 0, triggered: 0, totalActive: 0, badgeText: null }
  }
  let activeTp = 0
  let activeSl = 0
  let triggered = 0
  for (const r of plan.rules) {
    if (r.status === 'active') {
      if (r.kind === 'take_profit' || r.kind === 'trailing_profit') activeTp += 1
      else activeSl += 1
    } else if (r.status === 'triggered') {
      triggered += 1
    }
  }
  const parts: string[] = []
  if (activeTp > 0) parts.push(`TP×${activeTp}`)
  if (activeSl > 0) parts.push(`SL×${activeSl}`)
  if (triggered > 0) parts.push(`執行×${triggered}`)
  return {
    activeTp,
    activeSl,
    triggered,
    totalActive: activeTp + activeSl,
    badgeText: parts.length > 0 ? parts.join(' · ') : null,
  }
}

interface DraftRule {
  key: string
  id?: string
  kind: PositionProtectionKind
  label: string
  triggerPrice: string
  triggerPct: string
  activationPrice: string
  activationPct: string
  trailingPct: string
  qtyMode: PositionProtectionQtyMode
  qtyPct: string
  qtyShares: string
  execType: PositionProtectionExecType
  slippagePct: string
}

interface PositionProtectionModalProps {
  open: boolean
  position: ManualPositionItem | null
  plan: PositionProtectionPlan | null
  accountId: BrokerType
  currency: CurrencyType
  colorScheme: ColorScheme
  livePrice?: number | null
  onClose: () => void
  onSaved: (plan: PositionProtectionPlan | null) => Promise<void> | void
  onNotify?: (msg: string) => void
}

let draftKeySeq = 1
function nextKey(): string {
  draftKeySeq += 1
  return `dr-${draftKeySeq}`
}

function roundPxStr(val: number, isTw: boolean): string {
  if (!Number.isFinite(val) || val <= 0) return ''
  if (isTw) {
    if (val >= 1000) return String(Math.round(val / 5) * 5)
    if (val >= 500) return String(Math.round(val))
    if (val >= 100) return (Math.round(val * 2) / 2).toFixed(1)
    if (val >= 50) return (Math.round(val * 10) / 10).toFixed(1)
    return (Math.round(val * 20) / 20).toFixed(2)
  }
  return val.toFixed(2)
}

function pctFromPrice(price: number, avgCost: number): string {
  if (!Number.isFinite(price) || price <= 0 || !Number.isFinite(avgCost) || avgCost <= 0) return ''
  return (((price - avgCost) / avgCost) * 100).toFixed(2)
}

function priceFromPct(pct: number, avgCost: number, isTw: boolean): string {
  if (!Number.isFinite(pct) || !Number.isFinite(avgCost) || avgCost <= 0) return ''
  const px = avgCost * (1 + pct / 100)
  return px > 0 ? roundPxStr(px, isTw) : ''
}

function ruleToDraft(r: PositionProtectionRule, avgCost: number, isTw: boolean): DraftRule {
  return {
    key: nextKey(),
    id: r.id,
    kind: r.kind,
    label: r.label || '',
    triggerPrice: r.trigger_price != null && r.trigger_price > 0 ? roundPxStr(r.trigger_price, isTw) : '',
    triggerPct:
      r.trigger_price != null && r.trigger_price > 0 ? pctFromPrice(r.trigger_price, avgCost) : '',
    activationPrice:
      r.activation_price != null && r.activation_price > 0 ? roundPxStr(r.activation_price, isTw) : '',
    activationPct:
      r.activation_price != null && r.activation_price > 0
        ? pctFromPrice(r.activation_price, avgCost)
        : '',
    trailingPct: r.trailing_pct != null && r.trailing_pct > 0 ? String(r.trailing_pct) : '5',
    qtyMode: r.qty_mode,
    qtyPct: r.qty_pct != null ? String(r.qty_pct) : '100',
    qtyShares: r.qty_shares != null ? String(r.qty_shares) : '',
    execType: r.exec_type,
    slippagePct: String(r.slippage_pct ?? (r.kind === 'stop_loss' || r.kind === 'trailing_stop' ? 1 : 0.5)),
  }
}

function makeBlankRule(
  kind: PositionProtectionKind,
  label: string,
  refBase: number,
  avgCost: number,
  pctOffset: number,
  qtyPct: number,
  isTw: boolean
): DraftRule {
  const isTp = kind === 'take_profit' || kind === 'trailing_profit'
  const targetPx = refBase > 0 ? refBase * (1 + pctOffset / 100) : 0
  const pxStr = targetPx > 0 ? roundPxStr(targetPx, isTw) : ''
  const pctStr = targetPx > 0 && avgCost > 0 ? pctFromPrice(targetPx, avgCost) : String(pctOffset)
  return {
    key: nextKey(),
    kind,
    label,
    triggerPrice: kind === 'take_profit' || kind === 'stop_loss' ? pxStr : '',
    triggerPct: kind === 'take_profit' || kind === 'stop_loss' ? pctStr : '',
    activationPrice: kind === 'trailing_profit' ? pxStr : '',
    activationPct: kind === 'trailing_profit' ? pctStr : '',
    trailingPct: kind === 'trailing_profit' ? '4' : '6',
    qtyMode: 'percent',
    qtyPct: String(qtyPct),
    qtyShares: '',
    execType: isTp ? 'protective_lmt' : 'market',
    slippagePct: isTp ? '0.5' : '1.0',
  }
}

export function PositionProtectionModal({
  open,
  position,
  plan,
  accountId,
  currency,
  colorScheme,
  livePrice = null,
  onClose,
  onSaved,
  onNotify,
}: PositionProtectionModalProps) {
  const isTw = isTwAccount(accountId)
  const dialog = useAppDialog()
  const colors = getMarketColors(colorScheme)
  const [drafts, setDrafts] = useState<DraftRule[]>([])
  const [allowImmediate, setAllowImmediate] = useState(false)
  const [saving, setSaving] = useState(false)
  const [deleting, setDeleting] = useState(false)
  const [errMsg, setErrMsg] = useState('')
  const loadedUpdatedAtRef = useRef<string | null>(null)
  const removedIdsRef = useRef<Set<string>>(new Set())
  const actionInFlightRef = useRef(false)

  const effPrice = useMemo(() => {
    if (livePrice != null && Number.isFinite(livePrice) && livePrice > 0) return livePrice
    if (position?.current_price != null && position.current_price > 0) return position.current_price
    return position?.avg_cost ?? 0
  }, [livePrice, position])

  const avgCost = position?.avg_cost ?? 0
  const heldShares = position?.shares ?? 0
  const symbol = position?.symbol ?? plan?.symbol ?? ''

  const triggeredRules = useMemo(
    () => (plan?.rules || []).filter((r) => r.status === 'triggered'),
    [plan]
  )
  const historyRules = useMemo(
    () =>
      (plan?.rules || []).filter(
        (r) => r.status === 'filled' || r.status === 'cancelled' || r.status === 'failed'
      ),
    [plan]
  )
  const nonActiveRuleIds = useMemo(
    () => new Set((plan?.rules || []).filter((r) => r.status !== 'active').map((r) => r.id)),
    [plan]
  )

  useEffect(() => {
    if (!open || !position) return
    setErrMsg('')
    setAllowImmediate(false)
    loadedUpdatedAtRef.current = plan?.updated_at ?? null
    removedIdsRef.current = new Set()
    const active = (plan?.rules || []).filter((r) => r.status === 'active')
    const triggered = (plan?.rules || []).filter((r) => r.status === 'triggered')
    if (active.length > 0) {
      setDrafts(active.map((r) => ruleToDraft(r, position.avg_cost, isTw)))
    } else if (triggered.length > 0) {
      setDrafts([])
    } else {
      const refBase =
        livePrice && livePrice > 0
          ? livePrice
          : position.current_price && position.current_price > 0
          ? position.current_price
          : position.avg_cost
      setDrafts([
        makeBlankRule('take_profit', 'TP1', refBase, position.avg_cost, 15, 100, isTw),
        makeBlankRule('stop_loss', 'SL1', refBase, position.avg_cost, -8, 100, isTw),
      ])
    }
  }, [open, position?.symbol]) // eslint-disable-line react-hooks/exhaustive-deps

  // Audit R2 P1 & P2-6: whenever plan.updated_at changes while open, prune rules that left Active
  // AND merge back any rule that re-armed into Active (e.g. partial-fill residual / chase / OCO)
  // so saving the modal can NEVER silently drop a re-armed stop-loss!
  useEffect(() => {
    if (!open || !position || !plan?.updated_at) return
    if (plan.updated_at === loadedUpdatedAtRef.current) return
    loadedUpdatedAtRef.current = plan.updated_at
    const serverActive = (plan.rules || []).filter((r) => r.status === 'active')
    setDrafts((prev) => {
      const pruned = prev.filter((d) => !d.id || !nonActiveRuleIds.has(d.id))
      const existingIds = new Set(pruned.map((d) => d.id).filter(Boolean) as string[])
      const merged: DraftRule[] = [...pruned]
      let addedCount = 0
      for (const r of serverActive) {
        if (!existingIds.has(r.id) && !removedIdsRef.current.has(r.id)) {
          merged.push(ruleToDraft(r, position.avg_cost, isTw))
          addedCount += 1
        }
      }
      const removedCount = prev.length - pruned.length
      if (addedCount > 0 || removedCount > 0) {
        setErrMsg(
          addedCount > 0
            ? '背景已有止盈／止損規則重新待命，已自動同步回編輯清單，請確認後再儲存'
            : '部分規則已在背景觸發或結案，已自動從編輯清單同步移除'
        )
      }
      return merged
    })
  }, [open, position, plan, nonActiveRuleIds, isTw])

  const tpDrafts = drafts.filter((d) => d.kind === 'take_profit' || d.kind === 'trailing_profit')
  const slDrafts = drafts.filter((d) => d.kind === 'stop_loss' || d.kind === 'trailing_stop')

  const sideUsage = (side: 'tp' | 'sl') => {
    const list = side === 'tp' ? tpDrafts : slDrafts
    const inflight = triggeredRules.filter((r) =>
      side === 'tp'
        ? r.kind === 'take_profit' || r.kind === 'trailing_profit'
        : r.kind === 'stop_loss' || r.kind === 'trailing_stop'
    )
    const inflightIds = new Set(inflight.map((r) => r.id))
    let pctSum = 0
    let sharesSum = 0
    for (const r of inflight) {
      if (r.qty_mode === 'percent') pctSum += r.qty_pct ?? 0
      else sharesSum += r.qty_shares ?? 0
    }
    for (const d of list) {
      if (d.id && inflightIds.has(d.id)) continue
      if (d.qtyMode === 'percent') pctSum += Number(d.qtyPct) || 0
      else sharesSum += Number(d.qtyShares) || 0
    }
    const equivPct =
      heldShares > 0 ? pctSum + (sharesSum / heldShares) * 100 : pctSum
    return { pctSum, sharesSum, equivPct }
  }

  const tpUsage = sideUsage('tp')
  const slUsage = sideUsage('sl')

  const crossedWarnings = useMemo(() => {
    if (effPrice <= 0) return []
    const warns: string[] = []
    for (const d of drafts) {
      const px = Number(d.triggerPrice)
      if (!Number.isFinite(px) || px <= 0) continue
      if (d.kind === 'take_profit' && px <= effPrice) {
        warns.push(`${d.label || '止盈'} 觸發價 ${fmtPrice(px, currency)} ≤ 現價 ${fmtPrice(effPrice, currency)}`)
      }
      if (d.kind === 'stop_loss' && px >= effPrice) {
        warns.push(`${d.label || '止損'} 觸發價 ${fmtPrice(px, currency)} ≥ 現價 ${fmtPrice(effPrice, currency)}`)
      }
    }
    return warns
  }, [drafts, effPrice, currency])

  if (!open || !position) return null

  const updateDraft = (key: string, patch: Partial<DraftRule>) => {
    setDrafts((prev) => prev.map((d) => (d.key === key ? { ...d, ...patch } : d)))
    setErrMsg('')
  }

  const removeDraft = (key: string) => {
    setDrafts((prev) => {
      const target = prev.find((d) => d.key === key)
      if (target?.id) removedIdsRef.current.add(target.id)
      return prev.filter((d) => d.key !== key)
    })
    setErrMsg('')
  }

  const addSideRule = (side: 'tp' | 'sl') => {
    const existingSide = side === 'tp' ? tpDrafts : slDrafts
    const idx = existingSide.length + 1
    const remPct = Math.max(0, Math.round((100 - (side === 'tp' ? tpUsage.equivPct : slUsage.equivPct)) * 10) / 10)
    const qty = remPct > 0 ? Math.min(remPct, 50) : 25
    const offset = side === 'tp' ? 10 * idx : -5 * idx
    const rule = makeBlankRule(
      side === 'tp' ? 'take_profit' : 'stop_loss',
      `${side === 'tp' ? 'TP' : 'SL'}${idx}`,
      effPrice || avgCost,
      avgCost,
      offset,
      qty,
      isTw
    )
    setDrafts((prev) => [...prev, rule])
  }

  const applyPreset = (preset: 'single' | 'tp3' | 'sl2' | 'trail_sl') => {
    const base = effPrice || avgCost
    setErrMsg('')
    setAllowImmediate(false)
    let nextDrafts: DraftRule[]
    if (preset === 'single') {
      nextDrafts = [
        makeBlankRule('take_profit', 'TP1', base, avgCost, 15, 100, isTw),
        makeBlankRule('stop_loss', 'SL1', base, avgCost, -8, 100, isTw),
      ]
    } else if (preset === 'tp3') {
      const keepSl = drafts.filter((d) => d.kind === 'stop_loss' || d.kind === 'trailing_stop')
      const trail = makeBlankRule('trailing_profit', '移動止盈', base, avgCost, 25, 40, isTw)
      trail.trailingPct = '5'
      nextDrafts = [
        makeBlankRule('take_profit', 'TP1', base, avgCost, 10, 30, isTw),
        makeBlankRule('take_profit', 'TP2', base, avgCost, 20, 30, isTw),
        trail,
        ...keepSl,
      ]
    } else if (preset === 'sl2') {
      const keepTp = drafts.filter((d) => d.kind === 'take_profit' || d.kind === 'trailing_profit')
      nextDrafts = [
        ...keepTp,
        makeBlankRule('stop_loss', 'SL1', base, avgCost, -5, 50, isTw),
        makeBlankRule('stop_loss', 'SL2', base, avgCost, -10, 50, isTw),
      ]
    } else {
      const keepTp = drafts.filter((d) => d.kind === 'take_profit' || d.kind === 'trailing_profit')
      const ts = makeBlankRule('trailing_stop', '移動止損', base, avgCost, -6, 100, isTw)
      ts.trailingPct = '6'
      nextDrafts = [...keepTp, ts]
    }
    const keptIds = new Set(nextDrafts.map((d) => d.id).filter(Boolean) as string[])
    for (const old of drafts) {
      if (old.id && !keptIds.has(old.id)) removedIdsRef.current.add(old.id)
    }
    setDrafts(nextDrafts)
  }

  const handleSave = async (clearHistory = false) => {
    if (actionInFlightRef.current || saving || deleting) return
    setErrMsg('')
    if (tpUsage.equivPct > 100.01) {
      setErrMsg(`止盈側合計賣出比例（${tpUsage.equivPct.toFixed(1)}%）超過 100%，請調整各批比例或股數`)
      return
    }
    if (slUsage.equivPct > 100.01) {
      setErrMsg(`止損側合計賣出比例（${slUsage.equivPct.toFixed(1)}%）超過 100%，請調整各批比例或股數`)
      return
    }
    if (crossedWarnings.length > 0 && !allowImmediate) {
      setErrMsg('部分規則的觸發價已穿越現價，請調整價格或勾選下方「允許立即觸發」確認框')
      return
    }

    const rules: PositionProtectionRuleInput[] = []
    for (const d of drafts) {
      // Audit P2-6: never re-submit a draft whose rule already triggered or completed in the background.
      if (d.id && nonActiveRuleIds.has(d.id)) continue
      const isTrailing = d.kind === 'trailing_profit' || d.kind === 'trailing_stop'
      const item: PositionProtectionRuleInput = {
        id: d.id,
        kind: d.kind,
        label: d.label.trim() || undefined,
        qty_mode: d.qtyMode,
        exec_type: d.execType,
        slippage_pct: Math.max(0, Number(d.slippagePct) || 0),
      }
      if (d.qtyMode === 'percent') {
        const qp = Number(d.qtyPct)
        if (!Number.isFinite(qp) || qp <= 0 || qp > 100) {
          setErrMsg(`${d.label || '規則'} 的賣出比例必須介於 0% 至 100%`)
          return
        }
        item.qty_pct = qp
      } else {
        const qs = Math.floor(Number(d.qtyShares))
        if (!Number.isFinite(qs) || qs <= 0) {
          setErrMsg(`${d.label || '規則'} 的賣出股數必須為大於 0 的整數`)
          return
        }
        item.qty_shares = qs
      }
      if (!isTrailing) {
        const tp = Number(d.triggerPrice)
        if (!Number.isFinite(tp) || tp <= 0) {
          setErrMsg(`${d.label || '規則'} 必須填入大於 0 的觸發價`)
          return
        }
        item.trigger_price = tp
      } else {
        const tr = Number(d.trailingPct)
        if (!Number.isFinite(tr) || tr < 0.1 || tr > 50) {
          setErrMsg(`${d.label || '規則'} 的回撤比例必須介於 0.1% 至 50%`)
          return
        }
        item.trailing_pct = tr
        if (d.kind === 'trailing_profit' && d.activationPrice.trim()) {
          const ap = Number(d.activationPrice)
          if (!Number.isFinite(ap) || ap <= 0) {
            setErrMsg(`${d.label || '移動止盈'} 的啟動價格式無效`)
            return
          }
          item.activation_price = ap
        }
      }
      rules.push(item)
    }

    actionInFlightRef.current = true
    setSaving(true)
    try {
      const saved = await api.savePositionProtections(
        symbol,
        {
          rules,
          allow_immediate_trigger: allowImmediate,
          clear_history: clearHistory,
          expected_updated_at: loadedUpdatedAtRef.current,
          removed_ids: Array.from(removedIdsRef.current),
        },
        accountId
      )
      await onSaved(saved)
      onNotify?.(`已儲存 ${symbol} 止盈止損計畫（待命 ${rules.length} 批）`)
      onClose()
    } catch (e) {
      const msg = (e as Error).message
      setErrMsg(msg)
      // On 409 optimistic-concurrency conflict, immediately refresh the latest server plan so re-armed rules appear!
      if (msg.includes('背景更新') || msg.includes('重新待命') || msg.includes('409')) {
        try {
          const all = await api.getPositionProtections(accountId)
          const latest = all.find((p) => p.symbol.toUpperCase() === symbol.toUpperCase()) ?? null
          if (latest) await onSaved(latest)
        } catch {
          // ignore refresh error; user still sees conflict message
        }
      }
    } finally {
      actionInFlightRef.current = false
      setSaving(false)
    }
  }

  const handleClearAll = async (clearHistory = false) => {
    if (actionInFlightRef.current || saving || deleting) return
    actionInFlightRef.current = true
    try {
      const activeSummary = summarizeProtectionPlan(plan)
      const modeLbl = isLiveAccount(accountId)
        ? isTw
          ? '【🔴 永豐台股實盤 LIVE】'
          : '【🔴 永豐美股實盤 LIVE】'
        : `【${accountShortLabel(accountId)}】`
      const ruleSummaryLine =
        activeSummary.totalActive > 0
          ? `目前伺服器待命規則：止損／移動止損 ${activeSummary.activeSl} 筆、止盈／移動止盈 ${activeSummary.activeTp} 筆（共 ${activeSummary.totalActive} 筆）。`
          : '目前無已啟用之待命規則（將清除伺服器上殘餘待命計畫）。'
      const ok = await dialog.confirm({
        title: `${modeLbl} 確認停用 ${symbol} 全部待命保護規則`,
        message: `${ruleSummaryLine}\n\n停用後，${symbol} 既有持倉將立即失去自動止損與移動止損保護（執行中委託不會被強制撤銷）。確定停用全部待命規則？`,
        confirmText: '確認停用全部規則',
        tone: isLiveAccount(accountId) ? 'danger' : 'warning',
      })
      if (!ok) return
      setDeleting(true)
      setErrMsg('')
      const res = await api.deletePositionProtections(symbol, accountId, clearHistory)
      await onSaved(res.plan ?? null)
      onNotify?.(
        res.kept_inflight && res.kept_inflight > 0
          ? `已清除 ${symbol} ${res.removed_active} 筆待命規則（保留 ${res.kept_inflight} 筆執行中委託）`
          : `已清除 ${symbol} 所有待命止盈止損規則`
      )
      onClose()
    } catch (e) {
      setErrMsg((e as Error).message)
    } finally {
      actionInFlightRef.current = false
      setDeleting(false)
    }
  }

  const estSharesFor = (d: DraftRule): number => {
    if (d.qtyMode === 'shares') return Math.min(Math.max(0, Math.floor(Number(d.qtyShares) || 0)), heldShares)
    const pct = Number(d.qtyPct) || 0
    if (pct >= 100) return heldShares
    return Math.max(heldShares > 0 && pct > 0 ? 1 : 0, Math.floor((heldShares * pct) / 100))
  }

  const renderRuleRow = (d: DraftRule, side: 'tp' | 'sl') => {
    const isTrailing = d.kind === 'trailing_profit' || d.kind === 'trailing_stop'
    const estSh = estSharesFor(d)
    const refTriggerPx =
      d.kind === 'take_profit' || d.kind === 'stop_loss'
        ? Number(d.triggerPrice) || 0
        : d.kind === 'trailing_stop'
        ? effPrice > 0
          ? effPrice * (1 - (Number(d.trailingPct) || 0) / 100)
          : 0
        : Number(d.activationPrice) > 0
        ? Number(d.activationPrice) * (1 - (Number(d.trailingPct) || 0) / 100)
        : 0
    const estPnl = estSh > 0 && refTriggerPx > 0 && avgCost > 0 ? (refTriggerPx - avgCost) * estSh : null

    return (
      <div
        key={d.key}
        className="space-y-2 rounded-lg border border-[#242830] bg-[#15181E] p-2.5 text-xs"
      >
        <div className="flex flex-wrap items-center justify-between gap-2">
          <div className="flex flex-wrap items-center gap-1.5">
            <select
              value={d.kind}
              onChange={(e) => {
                const nk = e.target.value as PositionProtectionKind
                const isTpKind = nk === 'take_profit' || nk === 'trailing_profit'
                updateDraft(d.key, {
                  kind: nk,
                  execType: isTpKind ? 'protective_lmt' : 'market',
                  slippagePct: isTpKind ? '0.5' : '1.0',
                })
              }}
              className="rounded border border-[#2C313C] bg-[#0F1115] px-2 py-1 text-[11px] font-semibold text-white focus:border-[#F96A24] focus:outline-none"
            >
              {side === 'tp' ? (
                <>
                  <option value="take_profit">固定止盈</option>
                  <option value="trailing_profit">移動止盈</option>
                </>
              ) : (
                <>
                  <option value="stop_loss">固定止損</option>
                  <option value="trailing_stop">移動止損</option>
                </>
              )}
            </select>
            <input
              type="text"
              value={d.label}
              onChange={(e) => updateDraft(d.key, { label: e.target.value })}
              placeholder={side === 'tp' ? 'TP1' : 'SL1'}
              maxLength={24}
              className="w-24 rounded border border-[#2C313C] bg-[#0F1115] px-2 py-1 font-mono-num text-[11px] text-white focus:border-[#F96A24] focus:outline-none"
            />
          </div>
          <div className="flex items-center gap-2">
            {estPnl != null && (
              <span className={`font-mono-num text-[11px] font-semibold ${colors.pnlText(estPnl)}`}>
                預估 {fmtSignedMoney(estPnl, currency, isTw ? 0 : 2)}
              </span>
            )}
            <button
              type="button"
              onClick={() => removeDraft(d.key)}
              className="rounded p-1 text-[#848E9C] hover:bg-[#F23645]/15 hover:text-[#F23645]"
              title="刪除此批次"
            >
              <Trash2 className="h-3.5 w-3.5" />
            </button>
          </div>
        </div>

        <div className="grid grid-cols-2 gap-2 sm:grid-cols-4">
          {!isTrailing ? (
            <>
              <label className="block">
                <span className="text-[10px] text-[#848E9C]">觸發價格 ({currency})</span>
                <input
                  type="number"
                  step="any"
                  value={d.triggerPrice}
                  onChange={(e) => {
                    const v = e.target.value
                    const num = Number(v)
                    updateDraft(d.key, {
                      triggerPrice: v,
                      triggerPct: num > 0 && avgCost > 0 ? pctFromPrice(num, avgCost) : '',
                    })
                  }}
                  className="mt-0.5 w-full rounded border border-[#2C313C] bg-[#0F1115] px-2 py-1 font-mono-num text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="block">
                <span className="text-[10px] text-[#848E9C]">相對均價 (%)</span>
                <input
                  type="number"
                  step="0.5"
                  value={d.triggerPct}
                  onChange={(e) => {
                    const v = e.target.value
                    const num = Number(v)
                    updateDraft(d.key, {
                      triggerPct: v,
                      triggerPrice: v !== '' && Number.isFinite(num) ? priceFromPct(num, avgCost, isTw) : '',
                    })
                  }}
                  className="mt-0.5 w-full rounded border border-[#2C313C] bg-[#0F1115] px-2 py-1 font-mono-num text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
            </>
          ) : d.kind === 'trailing_profit' ? (
            <>
              <label className="block">
                <span className="text-[10px] text-[#848E9C]">啟動價（留空立即）</span>
                <input
                  type="number"
                  step="any"
                  value={d.activationPrice}
                  onChange={(e) => {
                    const v = e.target.value
                    const num = Number(v)
                    updateDraft(d.key, {
                      activationPrice: v,
                      activationPct: num > 0 && avgCost > 0 ? pctFromPrice(num, avgCost) : '',
                    })
                  }}
                  placeholder="立即追蹤"
                  className="mt-0.5 w-full rounded border border-[#2C313C] bg-[#0F1115] px-2 py-1 font-mono-num text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <label className="block">
                <span className="text-[10px] text-[#848E9C]">高點回撤 (%)</span>
                <input
                  type="number"
                  step="0.5"
                  min="0.1"
                  max="50"
                  value={d.trailingPct}
                  onChange={(e) => updateDraft(d.key, { trailingPct: e.target.value })}
                  className="mt-0.5 w-full rounded border border-[#2C313C] bg-[#0F1115] px-2 py-1 font-mono-num text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
            </>
          ) : (
            <>
              <label className="block">
                <span className="text-[10px] text-[#848E9C]">自高點回撤 (%)</span>
                <input
                  type="number"
                  step="0.5"
                  min="0.1"
                  max="50"
                  value={d.trailingPct}
                  onChange={(e) => updateDraft(d.key, { trailingPct: e.target.value })}
                  className="mt-0.5 w-full rounded border border-[#2C313C] bg-[#0F1115] px-2 py-1 font-mono-num text-white focus:border-[#F96A24] focus:outline-none"
                />
              </label>
              <div className="flex flex-col justify-end pb-1">
                <span className="text-[10px] text-[#848E9C]">初始動態止損線</span>
                <span className="mt-0.5 font-mono-num text-xs font-semibold text-rose-300">
                  {effPrice > 0 && Number(d.trailingPct) > 0
                    ? fmtPrice(effPrice * (1 - Number(d.trailingPct) / 100), currency)
                    : '—'}
                </span>
              </div>
            </>
          )}

          {/* Quantity */}
          <div className="block">
            <div className="flex items-center justify-between text-[10px] text-[#848E9C]">
              <span>賣出量（約 {estSh.toLocaleString()} 股）</span>
              <button
                type="button"
                onClick={() =>
                  updateDraft(d.key, {
                    qtyMode: d.qtyMode === 'percent' ? 'shares' : 'percent',
                    qtyShares: d.qtyShares || String(Math.max(estSh, 1)),
                  })
                }
                className="text-[#F96A24] hover:underline"
              >
                切{d.qtyMode === 'percent' ? '股數' : '%'}
              </button>
            </div>
            {d.qtyMode === 'percent' ? (
              <div className="relative mt-0.5">
                <input
                  type="number"
                  step="5"
                  min="1"
                  max="100"
                  value={d.qtyPct}
                  onChange={(e) => updateDraft(d.key, { qtyPct: e.target.value })}
                  className="w-full rounded border border-[#2C313C] bg-[#0F1115] py-1 pl-2 pr-6 font-mono-num text-white focus:border-[#F96A24] focus:outline-none"
                />
                <span className="pointer-events-none absolute right-2 top-1/2 -translate-y-1/2 text-[10px] text-[#848E9C]">
                  %
                </span>
              </div>
            ) : (
              <div className="relative mt-0.5">
                <input
                  type="number"
                  step={isTw ? 100 : 1}
                  min="1"
                  value={d.qtyShares}
                  onChange={(e) => updateDraft(d.key, { qtyShares: e.target.value })}
                  className="w-full rounded border border-[#2C313C] bg-[#0F1115] py-1 pl-2 pr-6 font-mono-num text-white focus:border-[#F96A24] focus:outline-none"
                />
                <span className="pointer-events-none absolute right-2 top-1/2 -translate-y-1/2 text-[10px] text-[#848E9C]">
                  股
                </span>
              </div>
            )}
          </div>

          {/* Execution type */}
          <div className="block">
            <span className="text-[10px] text-[#848E9C]">觸發送單方式</span>
            <div className="mt-0.5 flex gap-1">
              <select
                value={d.execType}
                onChange={(e) =>
                  updateDraft(d.key, { execType: e.target.value as PositionProtectionExecType })
                }
                className="min-w-0 flex-1 rounded border border-[#2C313C] bg-[#0F1115] px-1.5 py-1 text-[11px] text-white focus:border-[#F96A24] focus:outline-none"
              >
                <option value="protective_lmt">保護限價</option>
                <option value="market">{isTw ? '積極讓價' : '市價 MKT'}</option>
              </select>
              {d.execType === 'protective_lmt' && (
                <input
                  type="number"
                  step="0.1"
                  min="0"
                  max="10"
                  value={d.slippagePct}
                  onChange={(e) => updateDraft(d.key, { slippagePct: e.target.value })}
                  title="向下讓價滑點保護 %"
                  className="w-12 rounded border border-[#2C313C] bg-[#0F1115] px-1 py-1 text-center font-mono-num text-[11px] text-white focus:border-[#F96A24] focus:outline-none"
                />
              )}
            </div>
          </div>
        </div>
      </div>
    )
  }

  return (
    <div
      className="fixed inset-0 z-50 flex items-center justify-center bg-black/75 p-2.5 sm:p-4"
      onClick={onClose}
    >
      <div
        className="flex max-h-[90vh] w-full max-w-2xl flex-col overflow-hidden rounded-2xl border border-[#2A2E37] bg-[#101216] shadow-2xl"
        onClick={(e) => e.stopPropagation()}
      >
        {/* Header */}
        <div className="flex items-center justify-between border-b border-[#22252C] px-4 py-3">
          <div className="flex items-center gap-2">
            <Shield className="h-4 w-4 text-[#F96A24]" />
            <div>
              <h2 className="text-sm font-bold text-white">
                {symbol} 持倉止盈止損設定（支援分批與移動追蹤）
              </h2>
              <p className="text-[11px] text-[#848E9C]">
                雲端即時串流盯盤 · 止盈與止損各自可配置至 100%（互為 OCO 封頂防超賣）
              </p>
            </div>
          </div>
          <button
            type="button"
            onClick={onClose}
            className="rounded-lg p-1 text-[#848E9C] hover:bg-[#1E2128] hover:text-white"
          >
            <X className="h-4 w-4" />
          </button>
        </div>

        {/* Position Summary Strip */}
        <div className="grid grid-cols-2 gap-2 border-b border-[#22252C] bg-[#14171D] px-4 py-2.5 font-mono-num text-xs sm:grid-cols-4">
          <div>
            <div className="text-[10px] text-[#848E9C]">持有股數</div>
            <div className="font-bold text-white">{heldShares.toLocaleString()} 股</div>
          </div>
          <div>
            <div className="text-[10px] text-[#848E9C]">持倉均價</div>
            <div className="font-bold text-sky-400">{fmtPrice(avgCost, currency)}</div>
          </div>
          <div>
            <div className="text-[10px] text-[#848E9C]">最新現價</div>
            <div className="font-bold text-white">
              {effPrice > 0 ? fmtPrice(effPrice, currency) : '—'}
            </div>
          </div>
          <div>
            <div className="text-[10px] text-[#848E9C]">未實現損益</div>
            <div className={`font-bold ${colors.pnlText(position.unrealized_pnl_usd)}`}>
              {fmtSignedMoney(position.unrealized_pnl_usd, currency, isTw ? 0 : 2)} (
              {fmtSignedPct(position.unrealized_pnl_pct)})
            </div>
          </div>
        </div>

        {/* Scrollable Body */}
        <div className="flex-1 space-y-4 overflow-y-auto p-4">
          {/* Quick Presets */}
          <div className="flex flex-wrap items-center gap-1.5 text-[11px]">
            <span className="text-[#848E9C]">快捷模板：</span>
            <button
              type="button"
              onClick={() => applyPreset('single')}
              className="rounded-md border border-[#2A2E37] bg-[#181B22] px-2.5 py-1 text-[#EAECEF] hover:border-[#F96A24]"
            >
              單筆 TP+15% / SL-8%
            </button>
            <button
              type="button"
              onClick={() => applyPreset('tp3')}
              className="rounded-md border border-emerald-500/30 bg-emerald-500/10 px-2.5 py-1 text-emerald-300 hover:bg-emerald-500/20"
            >
              三批止盈 (+10%/+20%/移動5%)
            </button>
            <button
              type="button"
              onClick={() => applyPreset('sl2')}
              className="rounded-md border border-rose-500/30 bg-rose-500/10 px-2.5 py-1 text-rose-300 hover:bg-rose-500/20"
            >
              兩批止損 (-5%/-10%)
            </button>
            <button
              type="button"
              onClick={() => applyPreset('trail_sl')}
              className="rounded-md border border-purple-500/30 bg-purple-500/10 px-2.5 py-1 text-purple-300 hover:bg-purple-500/20"
            >
              移動止損 (-6% 全出)
            </button>
          </div>

          {/* TP Section */}
          <div className="space-y-2">
            <div className="flex items-center justify-between">
              <div className="flex items-center gap-2">
                <TrendingUp className="h-4 w-4 text-emerald-400" />
                <span className="text-xs font-bold text-white">止盈規則（TP / 移動止盈）</span>
                <span
                  className={`rounded px-1.5 py-0.5 font-mono-num text-[10px] font-semibold ${
                    tpUsage.equivPct > 100.01
                      ? 'bg-[#F23645]/20 text-[#F23645]'
                      : 'bg-emerald-500/15 text-emerald-300'
                  }`}
                >
                  已配置 {tpUsage.equivPct.toFixed(0)}% / 100%
                </span>
              </div>
              <button
                type="button"
                onClick={() => addSideRule('tp')}
                className="inline-flex items-center gap-1 rounded-md bg-emerald-500/15 px-2 py-1 text-[11px] font-semibold text-emerald-300 hover:bg-emerald-500/25"
              >
                <Plus className="h-3 w-3" /> 新增止盈批
              </button>
            </div>
            {tpDrafts.length === 0 ? (
              <div className="rounded-lg border border-dashed border-[#242830] py-3 text-center text-[11px] text-[#5E6673]">
                尚未設定止盈規則（點右上「新增止盈批」）
              </div>
            ) : (
              <div className="space-y-2">{tpDrafts.map((d) => renderRuleRow(d, 'tp'))}</div>
            )}
          </div>

          {/* SL Section */}
          <div className="space-y-2">
            <div className="flex items-center justify-between">
              <div className="flex items-center gap-2">
                <TrendingDown className="h-4 w-4 text-[#F23645]" />
                <span className="text-xs font-bold text-white">止損規則（SL / 移動止損）</span>
                <span
                  className={`rounded px-1.5 py-0.5 font-mono-num text-[10px] font-semibold ${
                    slUsage.equivPct > 100.01
                      ? 'bg-[#F23645]/20 text-[#F23645]'
                      : 'bg-rose-500/15 text-rose-300'
                  }`}
                >
                  已配置 {slUsage.equivPct.toFixed(0)}% / 100%
                </span>
              </div>
              <button
                type="button"
                onClick={() => addSideRule('sl')}
                className="inline-flex items-center gap-1 rounded-md bg-rose-500/15 px-2 py-1 text-[11px] font-semibold text-rose-300 hover:bg-rose-500/25"
              >
                <Plus className="h-3 w-3" /> 新增止損批
              </button>
            </div>
            {slDrafts.length === 0 ? (
              <div className="rounded-lg border border-dashed border-[#242830] py-3 text-center text-[11px] text-[#5E6673]">
                尚未設定止損規則（點右上「新增止損批」）
              </div>
            ) : (
              <div className="space-y-2">{slDrafts.map((d) => renderRuleRow(d, 'sl'))}</div>
            )}
          </div>

          {/* Crossed-price guard */}
          {crossedWarnings.length > 0 && (
            <div className="space-y-1.5 rounded-lg border border-amber-500/40 bg-amber-950/25 p-3 text-xs text-amber-200">
              <div className="flex items-center gap-1.5 font-semibold text-amber-300">
                <AlertTriangle className="h-4 w-4 shrink-0" />
                以下觸發價已穿越目前市價，開盤時將立即送出賣單：
              </div>
              <ul className="list-disc pl-5 text-[11px]">
                {crossedWarnings.map((w, i) => (
                  <li key={i}>{w}</li>
                ))}
              </ul>
              <label className="mt-1 flex cursor-pointer items-center gap-2 text-[11px] font-semibold text-white">
                <input
                  type="checkbox"
                  checked={allowImmediate}
                  onChange={(e) => setAllowImmediate(e.target.checked)}
                  className="accent-[#F96A24]"
                />
                我已確認價格無誤，允許立即觸發賣出
              </label>
            </div>
          )}

          {/* In-flight & History */}
          {(triggeredRules.length > 0 || historyRules.length > 0) && (
            <div className="space-y-2 border-t border-[#22252C] pt-3">
              <div className="flex items-center justify-between text-[11px]">
                <span className="font-semibold text-[#B7BDC6]">
                  執行中與已結案紀錄 ({triggeredRules.length + historyRules.length})
                </span>
                {historyRules.length > 0 && (
                  <button
                    type="button"
                    disabled={saving}
                    onClick={() => handleSave(true)}
                    className="text-[#848E9C] hover:text-white"
                  >
                    儲存並清除已結案紀錄
                  </button>
                )}
              </div>
              <div className="space-y-1.5">
                {[...triggeredRules, ...historyRules].map((r) => (
                  <div
                    key={r.id}
                    className="flex flex-wrap items-center justify-between gap-2 rounded-lg border border-[#1E222A] bg-[#13151A] px-2.5 py-1.5 text-[11px]"
                  >
                    <div className="flex items-center gap-2">
                      <span
                        className={`rounded px-1.5 py-0.5 text-[10px] font-bold ${
                          r.status === 'triggered'
                            ? 'bg-amber-500/20 text-amber-300'
                            : r.status === 'filled'
                            ? 'bg-[#00B578]/20 text-[#00B578]'
                            : r.status === 'failed'
                            ? 'bg-[#F23645]/20 text-[#F23645]'
                            : 'bg-[#22252C] text-[#848E9C]'
                        }`}
                      >
                        {r.status === 'triggered'
                          ? '委託執行中'
                          : r.status === 'filled'
                          ? '已成交'
                          : r.status === 'failed'
                          ? '失敗'
                          : '已結案'}
                      </span>
                      <span className="font-mono-num font-semibold text-white">{r.label}</span>
                      {r.trigger_price != null && (
                        <span className="font-mono-num text-[#848E9C]">
                          觸發 {fmtPrice(r.trigger_price, currency)}
                        </span>
                      )}
                      {r.filled_shares > 0 && (
                        <span className="font-mono-num text-[#00B578]">
                          成交 {r.filled_shares} 股
                          {r.avg_fill_price ? ` @ ${fmtPrice(r.avg_fill_price, currency)}` : ''}
                        </span>
                      )}
                    </div>
                    {r.last_error && (
                      <span className="max-w-xs truncate text-[10px] text-amber-300" title={r.last_error}>
                        {r.last_error}
                      </span>
                    )}
                  </div>
                ))}
              </div>
            </div>
          )}

          {errMsg && (
            <div className="rounded-lg border border-[#F23645]/45 bg-[#F23645]/10 px-3 py-2 text-xs text-[#F23645]">
              {errMsg}
            </div>
          )}
        </div>

        {/* Footer */}
        <div className="flex flex-wrap items-center justify-between gap-3 border-t border-[#22252C] bg-[#0D0F13] px-4 py-3">
          <div className="border-r border-[#2B2F36]/70 pr-3">
            <button
              type="button"
              disabled={deleting || saving}
              onClick={() => handleClearAll(false)}
              className="inline-flex items-center gap-1.5 rounded-lg border border-[#F23645]/45 bg-[#F23645]/10 px-3 py-1.5 text-xs font-semibold text-[#F23645] hover:bg-[#F23645]/20 disabled:opacity-40"
            >
              <Trash2 className="h-3.5 w-3.5" />
              {deleting ? '清除中...' : '停用全部待命規則'}
            </button>
          </div>
          <div className="flex items-center gap-2">
            <button
              type="button"
              onClick={onClose}
              className="rounded-lg bg-[#1E2128] px-3.5 py-1.5 text-xs font-semibold text-[#EAECEF] hover:bg-[#282C35]"
            >
              取消
            </button>
            <button
              type="button"
              disabled={saving || deleting}
              onClick={() => handleSave(false)}
              className="inline-flex items-center gap-1.5 rounded-lg bg-[#F96A24] px-4 py-1.5 text-xs font-bold text-white hover:bg-[#FF7A38] disabled:opacity-50"
            >
              <CheckCircle2 className="h-3.5 w-3.5" />
              {saving ? '儲存中...' : `儲存計畫 (${drafts.length} 批)`}
            </button>
          </div>
        </div>
      </div>
    </div>
  )
}
