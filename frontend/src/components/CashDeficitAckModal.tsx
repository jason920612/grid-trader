import { useEffect, useRef, useState } from 'react'
import { AlertTriangle, CheckCircle2, FileText, ShieldCheck, X } from 'lucide-react'
import { api, createIdempotencyKey, isDefiniteRejectionError } from '../api'
import type { AcknowledgeCashDeficitResult, BrokerType, CurrencyType } from '../types'
import { fmtMoney, fmtSignedMoney } from '../utils/format'

interface CashDeficitAckModalProps {
  open: boolean
  onClose: () => void
  accountId: BrokerType
  accountLabel: string
  currency: CurrencyType
  hideBalance?: boolean
  skimmedPool?: number
  brokerCash?: number | null
  localExpected?: number | null
  diffAmount?: number | null
  onAcknowledged: (res: AcknowledgeCashDeficitResult) => Promise<void>
}

interface ReasonPreset {
  label: string
  reduceCapital: boolean
  deductSkimmedFirst: boolean
}

const BASE_REASON_PRESETS: ReasonPreset[] = [
  { label: '轉出資金', reduceCapital: true, deductSkimmedFirst: false },
  { label: '銀行扣款／匯費或手續費', reduceCapital: false, deductSkimmedFirst: false },
  { label: '於券商 App 另行扣款或提領', reduceCapital: true, deductSkimmedFirst: false },
  { label: '帳本初始差額對齊', reduceCapital: false, deductSkimmedFirst: false },
]

export function CashDeficitAckModal({
  open,
  onClose,
  accountId,
  accountLabel,
  currency,
  hideBalance = false,
  skimmedPool = 0,
  brokerCash,
  localExpected,
  diffAmount,
  onAcknowledged,
}: CashDeficitAckModalProps) {
  const [reason, setReason] = useState('轉出資金')
  const [reduceCapital, setReduceCapital] = useState(true)
  const [deductSkimmedFirst, setDeductSkimmedFirst] = useState(false)
  const [submitting, setSubmitting] = useState(false)
  const [error, setError] = useState('')
  const idemRef = useRef<{ sig: string; key: string } | null>(null)
  const inFlightRef = useRef(false)

  const presets: ReasonPreset[] =
    skimmedPool > 0
      ? [
          BASE_REASON_PRESETS[0],
          { label: '提領已抽水獲利', reduceCapital: false, deductSkimmedFirst: true },
          ...BASE_REASON_PRESETS.slice(1),
        ]
      : BASE_REASON_PRESETS

  useEffect(() => {
    if (!open) return
    setReason('轉出資金')
    setReduceCapital(true)
    setDeductSkimmedFirst(false)
    setError('')
    idemRef.current = null
  }, [open, accountId])

  useEffect(() => {
    if (!open) return
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === 'Escape' && !submitting) onClose()
    }
    document.addEventListener('keydown', onKeyDown)
    return () => document.removeEventListener('keydown', onKeyDown)
  }, [open, submitting, onClose])

  if (!open) return null

  const cleanReason = reason.replace(/[\r\n\t]/g, ' ').trim()
  const cpCount = Array.from(cleanReason).length
  const canSubmit = !submitting && cpCount >= 1 && cpCount <= 120

  const handleSubmit = async (e: React.FormEvent) => {
    e.preventDefault()
    if (!canSubmit || inFlightRef.current) return
    inFlightRef.current = true
    setSubmitting(true)
    setError('')
    const sig = `${accountId}|${cleanReason}|${reduceCapital ? '1' : '0'}|${deductSkimmedFirst ? '1' : '0'}`
    if (!idemRef.current || idemRef.current.sig !== sig) {
      idemRef.current = { sig, key: createIdempotencyKey('ackdef') }
    }
    const key = idemRef.current.key
    try {
      const res = await api.acknowledgeCashDeficit(
        {
          reason: cleanReason,
          reduce_total_capital: reduceCapital,
          deduct_skimmed_first: deductSkimmedFirst,
        },
        accountId,
        key
      )
      idemRef.current = null
      await onAcknowledged(res)
      onClose()
    } catch (err) {
      if (isDefiniteRejectionError(err)) {
        idemRef.current = null
      }
      setError((err as Error).message || '對齊失敗，請稍後重試')
    } finally {
      setSubmitting(false)
      inFlightRef.current = false
    }
  }

  return (
    <div
      className="fixed inset-0 z-50 flex items-center justify-center bg-black/75 p-3 backdrop-blur-xs"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget && !submitting) onClose()
      }}
    >
      <div className="w-full max-w-md overflow-hidden rounded-2xl border border-[#2B2F36] bg-[#121316] shadow-2xl">
        <div className="flex items-center justify-between border-b border-[#22252C] px-4 py-3">
          <div className="flex flex-wrap items-center gap-2">
            <FileText className="h-4 w-4 shrink-0 text-[#F96A24]" />
            <h3 className="text-sm font-bold text-white">登記資金短少原因並解除警示</h3>
            <span className="rounded bg-[#F96A24]/15 px-1.5 py-0.5 text-[10px] font-semibold text-[#F96A24]">
              {accountLabel}
            </span>
          </div>
          <button
            type="button"
            disabled={submitting}
            onClick={onClose}
            className="rounded-lg p-1 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white disabled:opacity-40"
            aria-label="關閉"
          >
            <X className="h-4 w-4" />
          </button>
        </div>

        <form onSubmit={handleSubmit} className="space-y-3.5 p-4 text-xs">
          {(brokerCash != null || localExpected != null || diffAmount != null) && (
            <div className="grid grid-cols-3 gap-2 rounded-xl border border-[#F23645]/30 bg-[#F23645]/10 p-2.5 font-mono-num">
              <div>
                <div className="text-[10px] text-[#848E9C]">券商實盤淨額</div>
                <div className="mt-0.5 text-xs font-bold text-white">
                  {hideBalance ? '••••' : brokerCash != null ? fmtMoney(brokerCash, currency) : '即時核對'}
                </div>
              </div>
              <div>
                <div className="text-[10px] text-[#848E9C]">本機帳本預期</div>
                <div className="mt-0.5 text-xs font-bold text-[#B7BDC6]">
                  {hideBalance ? '••••' : localExpected != null ? fmtMoney(localExpected, currency) : '—'}
                </div>
              </div>
              <div>
                <div className="text-[10px] text-[#FF8A93]">預估短少差額</div>
                <div className="mt-0.5 text-xs font-bold text-[#FF8A93]">
                  {hideBalance ? '••••' : diffAmount != null ? fmtSignedMoney(diffAmount, currency) : '即時重查'}
                </div>
              </div>
            </div>
          )}

          <div>
            <div className="mb-1.5 text-[11px] font-semibold text-[#B7BDC6]">快速填入常見原因</div>
            <div className="flex flex-wrap gap-1.5">
              {presets.map((p) => {
                const active = cleanReason === p.label
                return (
                  <button
                    key={p.label}
                    type="button"
                    onClick={() => {
                      setReason(p.label)
                      setReduceCapital(p.reduceCapital)
                      setDeductSkimmedFirst(p.deductSkimmedFirst)
                    }}
                    className={`rounded-lg border px-2.5 py-1 text-[11px] font-medium transition ${
                      active
                        ? 'border-[#F96A24] bg-[#F96A24]/20 text-[#F96A24]'
                        : 'border-[#2B2F36] bg-[#1B1D22] text-[#B7BDC6] hover:border-[#3E434D] hover:text-white'
                    }`}
                  >
                    {p.label}
                  </button>
                )
              })}
            </div>
          </div>

          <div>
            <div className="mb-1 flex items-center justify-between">
              <label htmlFor="cash-deficit-reason-input" className="text-[11px] font-semibold text-white">
                短少原因說明 <span className="text-[#F23645]">*</span>
              </label>
              <span className={`font-mono-num text-[10px] ${cpCount > 120 ? 'text-[#F23645]' : 'text-[#848E9C]'}`}>
                {cpCount} / 120
              </span>
            </div>
            <input
              id="cash-deficit-reason-input"
              type="text"
              value={reason}
              onChange={(e) => setReason(e.target.value)}
              placeholder="例如：轉出資金至他行、銀行匯費扣款..."
              maxLength={140}
              autoFocus
              className="w-full rounded-lg border border-[#2B2F36] bg-[#0B0C0E] px-3 py-2 text-xs text-white placeholder-[#5E6673] focus:border-[#F96A24] focus:outline-none"
            />
          </div>

          <div className="space-y-2">
            <label className="flex cursor-pointer items-start gap-2 rounded-lg border border-[#22252C] bg-[#16181D] p-2.5">
              <input
                type="checkbox"
                checked={reduceCapital}
                onChange={(e) => setReduceCapital(e.target.checked)}
                className="mt-0.5 accent-[#F96A24]"
              />
              <div>
                <div className="font-semibold text-white">同步從總本金基準扣除</div>
                <div className="mt-0.5 text-[10px] text-[#848E9C]">
                  若為「轉出資金」建議勾選；若為提領抽水獲利、銀行手續費或帳本初始誤差則可取消
                </div>
              </div>
            </label>

            {skimmedPool > 0 && (
              <label className="flex cursor-pointer items-start gap-2 rounded-lg border border-[#22252C] bg-[#16181D] p-2.5">
                <input
                  type="checkbox"
                  checked={deductSkimmedFirst}
                  onChange={(e) => setDeductSkimmedFirst(e.target.checked)}
                  className="mt-0.5 accent-[#F96A24]"
                />
                <div>
                  <div className="font-semibold text-white">
                    優先從已抽水現金池扣除（現有 {hideBalance ? '••••' : fmtMoney(skimmedPool, currency)}）
                  </div>
                  <div className="mt-0.5 text-[10px] text-[#848E9C]">
                    若本次匯出的是已停利抽水獲利，勾選此項會先扣減抽水池再扣交易現金
                  </div>
                </div>
              </label>
            )}
          </div>

          <div className="flex items-start gap-2 rounded-lg border border-emerald-500/25 bg-emerald-500/8 p-2.5 text-[11px] text-emerald-200">
            <ShieldCheck className="mt-0.5 h-4 w-4 shrink-0 text-emerald-400" />
            <span>
              防違約安全機制：確認時將先同步券商委託、即時重查最新餘額與未交割款，僅執行<strong>單向向下對齊</strong>（絕不虛增購買力），並將原因寫入資金流水帳；若有在途買單會先提醒撤單或待成交同步以免重複扣款。
            </span>
          </div>

          {error && (
            <div className="flex items-start gap-1.5 rounded-lg border border-[#F23645]/40 bg-[#F23645]/15 px-3 py-2 text-[11px] text-[#FF8A93]">
              <AlertTriangle className="mt-0.5 h-3.5 w-3.5 shrink-0 text-[#F23645]" />
              <span>{error}</span>
            </div>
          )}

          <div className="flex items-center justify-end gap-2 pt-1">
            <button
              type="button"
              disabled={submitting}
              onClick={onClose}
              className="rounded-lg bg-[#1B1D22] px-3.5 py-2 text-xs font-medium text-[#B7BDC6] hover:bg-[#252830] hover:text-white disabled:opacity-40"
            >
              取消
            </button>
            <button
              type="submit"
              disabled={!canSubmit}
              className="inline-flex items-center gap-1.5 rounded-lg bg-[#F96A24] px-4 py-2 text-xs font-bold text-white hover:bg-[#FF7A38] disabled:cursor-not-allowed disabled:opacity-45"
            >
              <CheckCircle2 className="h-3.5 w-3.5" />
              {submitting ? '同步並對齊中...' : '確認原因並解除警示'}
            </button>
          </div>
        </form>
      </div>
    </div>
  )
}
