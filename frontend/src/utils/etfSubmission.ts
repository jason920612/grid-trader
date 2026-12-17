import {
  api, getUnresolvedUnknownOrders, pendingEtfResumeKey, reconcilePendingUnknownOrders, trackEtfRetirement,
} from '../api.ts'
import type { BrokerType, CustomETFTradeResult } from '../types'
import { etfReceipt, isRetiredEtfBasket } from './etfReceipt.ts'
import { plannedBasket, priorEtfCount, reportedBasket, type EtfTicket, type BasketPreview } from './etfPlan.ts'
import { etfQuoteBlock } from './etfTradeControls.ts'
import { orderCheckPlace } from './marketCopy.ts'
import { orderNotice } from './orderNotice.ts'
import { beginOrderSubmission } from './orderSubmissionGuard.ts'

export const etfActionLabel = { BUY: '買進', SELL: '賣出', REBALANCE: '再平衡' }

export { reportedBasket } from './etfPlan.ts'

export async function submitEtfOrder(
  etf: EtfTicket,
  payload: Parameters<typeof api.tradeCustomETF>[1],
  account: BrokerType,
  tradeIdemRef: { current: { sig: string; key: string } | null },
  nextOpen?: string,
  preview?: BasketPreview
) {
  const { action, budget_usd, sell_ratio_pct, tif, slippage_limit_pct } = payload
  const sig = [
    account, etf.id, action,
    action === 'BUY' ? budget_usd?.toFixed(2) : '',
    action === 'SELL' ? sell_ratio_pct?.toFixed(2) : '',
    tif, slippage_limit_pct?.toFixed(2),
  ].join('|')
  const verb = etfActionLabel[action]
  const summary = `自組 ETF ${etf.ticker} ${verb}`
  const basket = plannedBasket(etf, preview, action)
  if (preview && !basket.children.length) {
    return { receipt: null, message: '目前沒有可執行的成分股委託，本次未送出。請核對預覽內容。' }
  }
  const quoteBlock = preview && etfQuoteBlock(preview, action)
  if (quoteBlock) return { receipt: null, message: quoteBlock }
  const resumeKey = action === 'SELL' && (preview?.has_pending_resume || etf.has_pending_resume)
    ? pendingEtfResumeKey(account, etf.id) : undefined
  const submission = beginOrderSubmission('etf', account, sig, 'etftrade', summary, { etf: basket })
  if (tradeIdemRef.current?.key !== submission.key) tradeIdemRef.current = { sig, key: submission.key }

  let result: CustomETFTradeResult
  try {
    result = await api.tradeCustomETF(etf.id, payload, account, submission.key)
  } catch (error) {
    const body = submission.outcomePayload(error)
    if (body && (body.etf_id == null || body.etf_id === etf.id) &&
      (Array.isArray(body.legs) || Array.isArray(body.compensations) ||
        typeof body.planned_count === 'number' || isRetiredEtfBasket(body))) {
      // HTTP 400 Unknown carries the same plan as a successful basket receipt.
      result = { ...body, etf_id: etf.id, unknown: !isRetiredEtfBasket(body),
        legs: Array.isArray(body.legs) ? body.legs : [] } as CustomETFTradeResult
    } else {
      const { rejected, message } = submission.fail(error,
        `${summary}結果不明。系統會自動核對，確認後才會解除警示。請先檢查${orderCheckPlace(account)}，切勿重複送單。`)
      if (!rejected) return { receipt: null, message }
      if (tradeIdemRef.current?.key === submission.key) tradeIdemRef.current = null
      const detail = orderNotice(error, undefined, '請核對交易條件。')
      return { receipt: null, message: `自組 ETF ${verb}未完成，對帳不會自動重新下單。${detail} 請核對委託紀錄。` }
    }
  }

  const previous = getUnresolvedUnknownOrders().find(row => row.key === submission.key)?.etf
  if (!result || (result.legs != null && (!Array.isArray(result.legs) || result.legs.some(leg => typeof leg?.status !== 'string'))) ||
    (result.compensations != null && !Array.isArray(result.compensations)) ||
    (result.idempotency_key && result.idempotency_key !== submission.key) ||
    (result.etf_id && result.etf_id !== etf.id) || (result.etf?.id && result.etf.id !== etf.id) ||
    (result.etf_basket_id && previous?.basketId && result.etf_basket_id !== previous.basketId)) {
    const message = `${summary}結果不明，回執與原委託不符。系統會自動核對，請先檢查${orderCheckPlace(account)}，切勿重複送單。`
    submission.markUnknown(message)
    return { receipt: null, message }
  }
  const expected = priorEtfCount(previous ?? basket, result.planned_count)
  const receipt = etfReceipt(result, account, nextOpen, expected)
  const detail = `${receipt.summary}。${receipt.quantities}。${receipt.guidance}`
  if (receipt.requiresReconciliation) {
    // A persistent alert can outlive a reservation or resume plan.
    const reason = receipt.queued || receipt.resumable
      ? '系統會自動核對，請查閱最新預約清單與歷史委託，勿重複下單。' : detail
    submission.markUnknown(reason, original => ({ etf: reportedBasket(original.etf ?? basket, result, receipt.resumable) }))
  } else {
    if (previous && receipt.cancelled) {
      reconcilePendingUnknownOrders(account, [], [{ ...result, idempotency_key: submission.key }])
    } else submission.clear()
    if (tradeIdemRef.current?.key === submission.key) tradeIdemRef.current = null
    if (resumeKey && !receipt.replay && !receipt.cancelled) trackEtfRetirement(account, resumeKey)
  }
  return { receipt, message: `${summary}${receipt.replay ? '（原委託最新狀態）' : ''}${receipt.unknown ? '結果不明' : ''}，${detail}` }
}
