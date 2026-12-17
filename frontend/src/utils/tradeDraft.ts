import type { PreviewResult } from '../types'

export type BotTemplate = 'wide_grid' | 'core_dca' | 'deep_martingale'

export function botDraft(template: BotTemplate, isTw: boolean) {
  const core = template === 'core_dca'
  const deep = template === 'deep_martingale'
  return {
    budgetUsd: isTw ? core ? '100000' : deep ? '200000' : '150000' : core ? '7709' : '19272',
    w1: core ? '34' : deep ? '20' : '25',
    w2: core ? '33' : deep ? '30' : '31',
    w3: core ? '33' : deep ? '50' : '44',
    d1: '0', d2: core ? '8' : '10', d3: core ? '16' : '20',
    tp1: deep ? '15' : '18', tp2: deep ? '28' : '30',
    trailingStop: deep ? '8' : '9', skimRatio: '70', manualRefHigh: '',
  }
}

type BotDraft = ReturnType<typeof botDraft>

export function botDraftInput(draft: BotDraft, field: keyof BotDraft,
  update: (field: keyof BotDraft, value: string) => void, validate: () => void) {
  return {
    type: 'text',
    inputMode: 'decimal' as const,
    value: draft[field],
    onChange: (event: { target: { value: string } }) => update(field, event.target.value),
    onBlur: validate,
  }
}

export function draftNumber(raw: string) {
  const value = raw.trim()
  if (!/^(?:\d+\.?\d*|\.\d+)$/.test(value)) return NaN
  const n = Number(value)
  return Number.isFinite(n) && n <= Number.MAX_SAFE_INTEGER ? n : NaN
}

// Keep draft strings untouched. Only a complete, valid ticket can produce a payload.
export function parseBotDraft(draft: BotDraft, isTw: boolean, useReferenceHigh: boolean) {
  const invalid = (error: string) => ({ error, values: null })
  const budget = draftNumber(draft.budgetUsd)
  if (!(budget >= (isTw ? 1000 : 500))) {
    return invalid(isTw ? '請輸入總投入額度，至少須為新台幣 1,000 元。' : '請輸入總投入額度，至少須為 500 美元。')
  }
  const high = useReferenceHigh && draft.manualRefHigh.trim() ? draftNumber(draft.manualRefHigh) : undefined
  if (high !== undefined && !(high > 0)) return invalid('參考高點須大於 0，留空可自動取得高點。')

  const weights = [draft.w1, draft.w2, draft.w3].map(draftNumber)
  const drops = [draft.d1, draft.d2, draft.d3].map(draftNumber)
  for (let i = 0; i < weights.length; i++) {
    if (!(weights[i] >= 0)) return invalid(`請輸入第 ${i + 1} 批權重，須為 0 或正數。`)
    if (!(drops[i] >= 0 && drops[i] < 95)) return invalid(`請輸入第 ${i + 1} 批跌幅，須為 0% 以上且小於 95%。`)
  }
  if (!weights.some(w => w > 0)) return invalid('分批權重不可全部為 0，請至少設定一批正權重。')

  const tp1 = draftNumber(draft.tp1)
  const tp2 = draftNumber(draft.tp2)
  const trailing = draftNumber(draft.trailingStop)
  const skim = draftNumber(draft.skimRatio)
  if (!(tp1 > 0 && tp1 < 500)) return invalid('請輸入第一階停利 TP1，須大於 0% 且小於 500%。')
  if (!(tp2 > tp1 && tp2 < 1000)) return invalid('請輸入第二階停利 TP2，須大於 TP1 且小於 1,000%。')
  if (!(trailing > 0 && trailing < 95)) return invalid('請輸入移動停損，須大於 0% 且小於 95%。')
  if (!(skim >= 0 && skim <= 100)) return invalid('請輸入利潤抽水比例，須介於 0% 至 100%。')
  return {
    error: '',
    values: {
      budget_usd: budget, tranche_weights: weights, buy_drops_pct: drops,
      tp1_pct: tp1, tp2_pct: tp2, trailing_stop_pct: trailing, skim_ratio_pct: skim,
      ...(high !== undefined ? { reference_high: high } : {}),
    },
  }
}

export function botPlanSummary(values: NonNullable<ReturnType<typeof parseBotDraft>['values']>, core: boolean) {
  const weights = values.tranche_weights
  const batches = `分 ${weights.length} 批，權重 ${weights.join(' / ')}，買進跌幅 ${values.buy_drops_pct.join('% / ')}%`
  const exits = core ? '核心分批建倉，不啟用 TP1、TP2 或移動停損，需手動賣出。'
    : `停利 TP1 +${values.tp1_pct}%、TP2 +${values.tp2_pct}%\n移動停損 ${values.trailing_stop_pct}%｜利潤抽水 ${values.skim_ratio_pct}%`
  return `${batches}\n${exits}`
}

export function botPreviewForTicket(
  preview: { sig: string; data: PreviewResult } | null, signature: string, error: string
) {
  const data = preview?.sig === signature && !error ? preview.data : null
  return { data, tradable: Boolean(data && !data.untradable_reason && data.budget_sufficient !== false) }
}

export function parseSpotDraft(shares: string, limit: string, target: string, market: boolean) {
  const quantity = draftNumber(shares)
  const price = draftNumber(limit)
  const error = !market && !(price > 0) ? '請輸入大於 0 的限價。'
    : target && !(draftNumber(target) > 0) ? '請輸入大於 0 的目標金額，或清空後直接輸入股數。'
    : !Number.isSafeInteger(quantity) || quantity <= 0 ? '請輸入大於 0 的整數股數。' : ''
  return { quantity, price, error }
}
