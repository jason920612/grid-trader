import { api } from '../api.ts'
import type { BrokerType, SpotOrderResult } from '../types'
import { isTwAccount } from './format.ts'
import { orderCheckPlace } from './marketCopy.ts'
import { beginOrderSubmission } from './orderSubmissionGuard.ts'
import { isAmbiguousOrderError, isDefiniteRejectionError, isProcessingConflict, type ApiRequestError } from './requestErrors.ts'
import { spotReceipt, type SpotOrderReceipt } from './spotReceipt.ts'

// Older servers identify a changed sale plan only in the detail.
const splitDrift = /(?:(?:拆單|賣出拆分)(?:計[畫劃]|方案)|可賣股數|預約交易日)已(?:變更|改變|變動)/

function sharesOutsideOrders(result: SpotOrderResult) {
  const summary = result.execution_summary
  const deferred = result.compensation || result.queued ? result.t1_deferred_quantity ?? 0 : 0
  return deferred + (summary?.blocked_shares ?? 0) + (summary?.unsent_shares ?? 0)
}

// One confirmation authorizes one POST. A changed split only refreshes the preview.
export async function submitSpotOrder(
  payload: Parameters<typeof api.placeSpotOrder>[0],
  account: BrokerType,
  signature: string,
  nextOpen: string,
  onRefreshPreview: () => void
): Promise<{ accepted: boolean; receipt: SpotOrderReceipt }> {
  const { symbol, action, quantity } = payload
  const ticket = { ...payload, account, nextOpen }
  const summary = `${action === 'BUY' ? '買進' : '賣出'} ${quantity.toLocaleString('zh-TW')} 股 ${symbol}`
  const submission = beginOrderSubmission('spot', account, signature, 'spot', summary, { spotSharesToVerify: quantity })
  const unknownWarning = `委託結果不明，請先檢查${orderCheckPlace(account)}，切勿重複送單。`
  let receipt: SpotOrderReceipt
  let result: SpotOrderResult | undefined
  let rejection: ApiRequestError | undefined
  let accepted = false
  try {
    result = await api.placeSpotOrder(payload, account, submission.key)
    receipt = spotReceipt(result, ticket)
    accepted = !receipt.unknown && !receipt.definitelyUnsent
  } catch (error) {
    const { status, code, spotResult, message, definitelyUnsent } = error as ApiRequestError
    const ambiguous = isAmbiguousOrderError(error)
    if (status === 409 && action === 'SELL' && isTwAccount(account) &&
        payload.expected_immediate_shares != null && payload.expected_deferred_shares != null &&
        !ambiguous && !spotResult?.compensation && !submission.hasUnknown() &&
        (code === 'split_plan_changed' || splitDrift.test(message))) {
      submission.clear()
      onRefreshPreview()
      return {
        accepted: false,
        receipt: {
          detailed: true, unknown: false,
          message: '賣出拆單計畫已變更，本次未建立委託。正在重新試算，請重新確認立即賣出與次一交易日預約的股數和時間。',
        },
      }
    }
    const rejected = isDefiniteRejectionError(error) &&
      (status !== 409 || (definitelyUnsent && submission.hasUnknown()))
    if (rejected) rejection = error as ApiRequestError
    if (spotResult) {
      result = spotResult
      receipt = spotReceipt({ ...spotResult, unknown: !rejected }, ticket)
    } else if (status === 409 && !isProcessingConflict(error)) {
      receipt = { detailed: true, unknown: true, message: unknownWarning }
      if (submission.hasUnknown()) return { accepted: false, receipt }
    } else if (rejected && definitelyUnsent) {
      receipt = { detailed: true, unknown: false, definitelyUnsent: true, message }
    } else {
      receipt = {
        detailed: false, unknown: !rejected,
        message: rejected ? `委託失敗：${message}` : ambiguous ? `⚠️ ${message}`
          : `⚠️ 委託結果不明（${message}），切勿重複送單！請先檢查${orderCheckPlace(account)}`,
      }
    }
  }
  if (rejection || receipt.definitelyUnsent) {
    const warning = submission.retryWarning(rejection ?? { definitelyUnsent: true }, unknownWarning,
      receipt.definitelyUnsent && !rejection?.writeQueueFull ? receipt.message : undefined)
    if (warning) return { accepted: false, receipt: { detailed: true, unknown: true, message: warning } }
  }
  if (receipt.unknown) {
    const outside = result && sharesOutsideOrders(result)
    submission.markUnknown(receipt.message, outside ? () => ({ spotSharesOutsideOrders: outside }) : undefined)
  } else {
    submission.clear()
  }
  return { accepted, receipt }
}
