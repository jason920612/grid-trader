import { useRef, useState } from 'react'
import { ArrowDownToLine, CheckCircle2, X } from 'lucide-react'
import {
  api,
  clearPendingOrderKey,
  getOrCreatePendingOrderKey,
  isDefiniteRejectionError,
  markPendingOrderUnknown,
} from '../api'
import type { BotItem, BrokerType, CurrencyType } from '../types'
import { fmtMoney } from '../utils/format'

interface ExtractGridProfitModalProps {
  bot: BotItem
  accountId: BrokerType
  currency: CurrencyType
  onClose: () => void
  onExtracted: (msg: string) => Promise<void>
}

export function ExtractGridProfitModal({
  bot,
  accountId,
  currency,
  onClose,
  onExtracted,
}: ExtractGridProfitModalProps) {
  const cg = bot.classic_grid
  const realized = cg?.realized_grid_profit_usd ?? 0
  const extracted = cg?.extracted_profit_usd ?? 0
  const withdrawable = Math.max(0, cg?.withdrawable_grid_profit_usd ?? realized - extracted)

  const [amountStr, setAmountStr] = useState(withdrawable > 0 ? withdrawable.toFixed(2) : '')
  const [submitting, setSubmitting] = useState(false)
  const [error, setError] = useState('')
  // CR-P1-12 + P2-10: Synchronous double-click lock + sessionStorage persistent idempotency & unknown-outcome alert.
  const inFlightRef = useRef(false)

  const handleConfirm = async () => {
    if (submitting || inFlightRef.current) return
    const val = Number(amountStr)
    if (!Number.isFinite(val) || val <= 0) {
      setError('請輸入大於 0 的提取金額')
      return
    }
    if (val > withdrawable + 0.005) {
      setError(`不可超過可提取上限 ${fmtMoney(withdrawable, currency)}`)
      return
    }
    const sig = `extract|${accountId}|${bot.id}|${val.toFixed(2)}`
    const summaryLabel = `提取 ${bot.symbol} 網格套利 ${fmtMoney(val, currency)}`
    const key = getOrCreatePendingOrderKey('bot', accountId, sig, 'cgext', summaryLabel)
    inFlightRef.current = true
    setSubmitting(true)
    setError('')
    try {
      const res = await api.extractGridProfit(bot.id, val, key, accountId)
      clearPendingOrderKey('bot', accountId, sig)
      await onExtracted(
        `已自 ${bot.name} 提取網格套利資金 ${fmtMoney(res.extracted_amount_usd, currency)} 至可安全轉出池！`
      )
      onClose()
    } catch (err: unknown) {
      const msg = err instanceof Error ? err.message : '提取失敗'
      if (isDefiniteRejectionError(err)) {
        clearPendingOrderKey('bot', accountId, sig)
        setError(msg)
      } else {
        markPendingOrderUnknown('bot', accountId, sig, summaryLabel, msg, key)
        setError(`⚠️ 提取結果不明（${msg}），重試將沿用原防重複鍵；建議先重新整理核對錢包餘額`)
      }
    } finally {
      inFlightRef.current = false
      setSubmitting(false)
    }
  }

  return (
    <div className="fixed inset-0 z-50 flex items-center justify-center bg-black/65 p-4 backdrop-blur-sm">
      <div
        className="w-full max-w-md rounded-2xl border border-[#2A2E39] bg-[#14161B] p-5 shadow-2xl"
        data-testid="extract-grid-profit-modal"
      >
        <div className="flex items-center justify-between">
          <div className="flex items-center gap-2">
            <ArrowDownToLine className="h-4 w-4 text-emerald-400" />
            <h3 className="text-sm font-bold text-white">提取網格套利資金</h3>
          </div>
          <button
            type="button"
            disabled={submitting}
            onClick={onClose}
            className="rounded p-1 text-[#848E9C] hover:text-white disabled:opacity-40"
          >
            <X className="h-4 w-4" />
          </button>
        </div>

        <p className="mt-2 text-xs leading-relaxed text-[#848E9C]">
          將 <b className="text-white">{bot.name}</b> 已實現的網格套利利潤從網格本金中撥出，直接轉入錢包
          <span className="text-emerald-300">「已抽水可提領／可安全轉出」</span>
          資金池，方便核對能安全轉出至銀行的確切金額，且不再計入網格內資金。
        </p>

        <div className="mt-3 space-y-1.5 rounded-xl border border-[#22252C] bg-[#0E1013] p-3 font-mono-num text-xs">
          <div className="flex justify-between">
            <span className="text-[#848E9C]">累積網格已實現套利</span>
            <span className="text-emerald-400">{fmtMoney(realized, currency)}</span>
          </div>
          <div className="flex justify-between">
            <span className="text-[#848E9C]">已提取套利總額</span>
            <span className="text-[#EAECEF]">{fmtMoney(extracted, currency)}</span>
          </div>
          <div className="flex justify-between border-t border-[#1E2128] pt-1.5 font-bold">
            <span className="text-white">目前可提取金額</span>
            <span className="text-[#F96A24]">{fmtMoney(withdrawable, currency)}</span>
          </div>
        </div>

        <div className="mt-3">
          <div className="flex items-center justify-between text-[11px] text-[#848E9C]">
            <span>本次提取金額 ({currency})</span>
            <button
              type="button"
              onClick={() => setAmountStr(withdrawable.toFixed(2))}
              className="font-semibold text-[#F96A24] hover:underline"
            >
              全額提取
            </button>
          </div>
          <input
            type="number"
            step="any"
            value={amountStr}
            onChange={(e) => setAmountStr(e.target.value)}
            data-testid="extract-amount-input"
            className="mt-1 w-full rounded-lg border border-[#2A2E39] bg-[#0B0C0E] px-3 py-2 font-mono-num text-sm text-white outline-none focus:border-[#F96A24]"
          />
        </div>

        {error && (
          <div className="mt-2.5 rounded-lg border border-rose-500/40 bg-rose-950/35 px-3 py-1.5 text-xs text-rose-300">
            {error}
          </div>
        )}

        <div className="mt-4 flex justify-end gap-2">
          <button
            type="button"
            disabled={submitting}
            onClick={onClose}
            className="rounded-lg border border-[#2A2E39] px-3.5 py-2 text-xs font-semibold text-[#848E9C] hover:text-white disabled:opacity-40"
          >
            取消
          </button>
          <button
            type="button"
            disabled={submitting || withdrawable <= 0}
            onClick={handleConfirm}
            data-testid="extract-confirm-btn"
            className="inline-flex items-center gap-1.5 rounded-lg bg-emerald-500 px-4 py-2 text-xs font-bold text-slate-950 hover:bg-emerald-400 disabled:opacity-45"
          >
            <CheckCircle2 className="h-3.5 w-3.5" />
            {submitting ? '提取中...' : '確認提取至可安全轉出池'}
          </button>
        </div>
      </div>
    </div>
  )
}
