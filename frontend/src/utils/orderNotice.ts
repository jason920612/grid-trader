import type { OrderRecord } from '../types'
import { isProcessingConflict, isReviewConflict } from './requestErrors.ts'

type NoticeOrder = Pick<OrderRecord, 'id' | 'symbol'>

const terms: Record<string, string> = {
  shioaji_live: '永豐美股實盤',
  shioaji_tw_live: '永豐台股實盤',
  shioaji_sim: '永豐模擬帳戶',
  shioaji_tw_sim: '永豐台股模擬帳戶',
  paper_tw: '台股紙上模擬',
  fee_usd: '手續費',
  fill_price: '成交均價',
  filled_quantity: '累計成交股數',
  broker_order_id: '券商單號',
  expected_revision: '委託版本',
  review_revision: '委託版本',
  fee_only: '僅修正手續費',
  mark_filled: '補登成交',
  mark_cancelled: '人工結案',
  markfilled: '補登成交',
  markcancelled: '人工結案',
  reverse_manual_fill: '沖銷人工補登',
  unknown: '結果待確認',
  submitted: '委託中',
  filled: '已成交',
  cancelled: '已撤單',
  rejected: '已拒單',
  expired: '已失效',
  queued: '排隊中',
  failed: '未完成',
  post_snap: '上次同步後的買單圈存',
  t0_debit_unconfirmed: '今日交割扣款尚未確認',
  broker_unhealthy: '券商連線異常',
  market_closed: '目前非交易時段',
  out_of_price_band: '委託價超出交易所允許範圍',
  insufficient_sellable_qty: '可賣股數不足',
  insufficient_shares: '可賣股數不足',
  insufficient_cash: '可用餘額不足',
  insufficient_funds: '可用餘額不足',
  cash_or_quota_limit: '資金或交易額度不足',
  disposition_prepay_required: '處置股需預收款券',
  ca_expired: '券商憑證已過期',
  rate_limited: '已達券商頻率限制',
  system_maintenance: '券商系統維護中',
  balance_unavailable: '暫時無法查詢餘額',
  cash_mismatch: '券商餘額與帳本不符',
  processing: '處理中',
  unauthorized_pin: '交易密碼驗證已失效，請重新輸入密碼解鎖',
  no_server_url: '尚未設定伺服器連線網址，請先完成連線設定',
  network_unreachable: '無法連線至交易伺服器，請檢查網路或服務狀態後重試',
}
const term = new RegExp('\\b(?:' + Object.keys(terms).join('|') + ')\\b', 'gi')
const fallback = '結果尚未確認。請重新整理並核對掛單、成交、圈存和餘額，確認前請勿重複操作。'
const diagnosticFragment = /\b(?:[45]\d\d\s+)?[A-Za-z_][^\n\u3400-\u9fff，。；！？：（）「」【】、｜]*/g

// Translate the exception fragment, retaining the surrounding amounts,
// recovery instructions and market notation (e.g. BRK.B, T+2, NT$).
function diagnosticText(fragment: string) {
  if (/(?:timed?\s*out|timeout|deadline exceeded|ETIMEDOUT)/i.test(fragment)) return '連線逾時'
  if (/\b(?:connection|connect|disconnected|broken pipe|network|socket|ECONN\w*|unexpected EOF|end of file)/i.test(fragment)) return '連線中斷'
  if (/\b(?:bad gateway|service unavailable|gateway|HTTP\s*5\d\d|unavailable)/i.test(fragment)) return '暫時無法取得服務回應'
  if (/\b(?:too many requests|rate limit)/i.test(fragment)) return '查詢過於頻繁'
  if (/\binsufficient (?:cash|funds|balance)/i.test(fragment)) return '可用餘額不足'
  if (/\b(?:invalid json|parse error|malformed|empty response)/i.test(fragment)) return '回應資料不完整'
  const internal = /\b(?:API|RPC|IPC|HTTP|SSL|TLS|ERR|ERROR|SQL|EOF|JSON|SDK|GRPC|DNS|TCP|OS|GEN)\b/i
  const tokens = fragment.match(/[A-Za-z_][\w.]*/g) ?? []
  if (!internal.test(fragment) && tokens.every(token =>
    /^(?:[A-Z]{1,5}(?:\.[A-Z])?|TP[12]|App|iOS|Android|WebSocket|GridTrader|Shioaji)$/.test(token))) return fragment
  return '服務回應異常'
}

// Strip diagnostics independently of the trader-facing explanation, including on the same line.
export function orderNotice(message: unknown, order?: NoticeOrder, otherwise = fallback): string {
  const raw = message && typeof message === 'object' && 'message' in message ? message.message : message
  if (typeof raw !== 'string' || !raw.trim()) return otherwise
  const translated = raw
    .replace(/\binsufficient (?:cash|funds|balance|buying power)\b/gi, '可用餘額不足')
    .replace(/\b(?:insufficient (?:shares|position)|not enough shares)\b/gi, '可賣股數不足')
    .replace(/^\s*(?:TW )?(?:sell )?split[ _-]plan(?: has)?[ _-]changed\b/i, '賣出拆單計畫已變更')
    .replace(/\b(?:order\.)?cycle_count\s*(?:<|&lt;)\s*bot\.cycle_count\b/gi, '這筆委託屬於先前的交易輪次')
    .replace(/\bX-Idempotency-Key\b/gi, '操作識別碼')
    .replace(/\bgen\s*[:=]\s*\d+[, ]*/gi, '')
    // Keep exception phrases together before mapping words like "failed" as order statuses.
    .replace(diagnosticFragment, fragment => /(?:\bfailed\s+to\b|\S+\s+failed\b|\w+Exception\b|\b(?:rpc|HTTP)\s+)/i.test(fragment)
      ? diagnosticText(fragment) : fragment)
    .replace(term, (word) => terms[word.toLowerCase()])
  // A raw enum or stack trace alone is not an explanation of the outcome.
  if (!/[\u3400-\u9fff]/.test(translated)) return otherwise
  const text = (order?.id ? translated.replaceAll(order.id, () => order.symbol) : translated)
    .replace(/\b(?:MANUAL|REJ)-[\w.-]+|\b[\da-f]{8}(?:-[\da-f]{4}){3}-[\da-f]{12}\b/gi, '')
    .replace(/\b(?:OrderStatus|TradeStatus|Status)(?:\.|::)/gi, '')
    .replace(/\bneeds_?review\b/gi, '待核對')
    .replace(/\bcancel_?pending\b/gi, '撤單確認中')
    .replace(/\bpending_?submit\b/gi, '送單中')
    .replace(/\bpartially_?filled\b/gi, '部分成交')
    .replace(/\bSessionNotEstablished\b/gi, '券商尚未連線')
    .replace(/^\s*(?:File ".*?", line \d+|at \S+ \().*$/gm, '')
    .replace(/\b(?:Traceback|sqlite\w*)[^\n\u3400-\u9fff，。；！？]*/gi, '')
    .replace(/^\s*Error:\s*(?=[\u3400-\u9fff])/i, '')
    .replace(diagnosticFragment, diagnosticText)
    .replace(/(手續費|處理中|成交均價|累計成交股數|券商單號)(?:\s*\1|[（(]\1[)）]) *(?=[\u3400-\u9fff，。]|$)/g, '$1')
    .replace(/（\s*）|\(\s*\)|「\s*」|\[\s*\]/g, '')
    .replace(/[ \t]+/g, ' ')
    .replace(/(?:\r?\n){3,}/g, '\n\n')
    .replace(/^[\s:：，。；|｜-]+|[\s:：，；|｜-]+$/g, '')
    .replace(/\s+([，。；！？])/g, '$1')
  if (!/[\u3400-\u9fff]/.test(text) || /^(?:錯誤|發生錯誤|操作失敗)[。！]?$/.test(text)) return otherwise
  return text
}

export const reviewConflictNotice = '這筆補登已沖銷或委託狀態已變更，本次未重複入帳。請核對最新委託狀態、成交明細與帳款，若仍需要更正，請重新發起人工核對。'
export const reversalConflictNotice = '這筆委託在開啟沖銷確認後已有更正或已沖銷。本次未執行沖銷，原有紀錄已保留。請核對最新成交明細與帳款，再決定是否重新發起沖銷。'
export const reviewProcessingNotice = '前次本機帳務核對仍在處理中，已保留原操作識別碼。請先重新整理並核對委託與帳款，確認前請勿重複操作。'

export function localReviewUnknown(reason: string): string {
  return '本機帳務核對' + reason + '，帳本是否已更新尚未確認。請重新整理並核對委託與帳款，確認前請勿重複操作。'
}

export function reviewErrorNotice(action: string, error: unknown, order?: NoticeOrder): string {
  if (isProcessingConflict(error)) return reviewProcessingNotice
  if (isReviewConflict(error)) return action === '沖銷' ? reversalConflictNotice : reviewConflictNotice
  const detail = orderNotice(error, order, '')
  if (!detail || /送單|委託結果不明|可能已送出|重複送出/.test(detail)) {
    return localReviewUnknown(detail.includes('逾時') ? '逾時' : '未完成')
  }
  if (detail.startsWith('本機帳務核對')) return detail
  return orderErrorNotice('本機' + action, detail)
}

export function orderErrorNotice(action: string, error: unknown, order?: NoticeOrder): string {
  const detail = orderNotice(error, order, '')
  const complete = /帳款|圈存|餘額|資金|入帳|對帳/.test(detail) && /請|切勿|系統會|自動/.test(detail)
  const check = complete ? '' : '圈存與餘額待核對。請先重新整理，確認委託與帳款前勿重複操作。'
  const stop = detail && !/[。！？]$/.test(detail) ? '。' : ''
  return action + '尚未確認。' + detail + stop + check
}
