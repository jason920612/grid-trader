import type { ConfirmOptions } from '../components/AppDialogProvider'
import type { BotItem, CurrencyType, TrancheState } from '../types'
import { estimateTrancheRemainingCost } from './botInstrument.ts'
import { fmtBotPrice, fmtMoney } from './format.ts'

/** Tranches a running bot would buy on its next tick at the current price (mirrors the engine's trigger rules). */
export function getImmediateBuyTranches(bot: BotItem): TrancheState[] {
  const price = bot.current_price
  if (price == null || price <= 0 || bot.buy_paused) return []
  const t1 = bot.tranches[0]
  const onlyT1 = bot.anchor_mode === 'deep_dip' && t1 && t1.status !== 'filled' && !t1.filled_shares
  const candidates = onlyT1 ? bot.tranches.slice(0, 1) : bot.tranches
  return candidates.filter(
    (t) => t.status === 'waiting' && t.planned_shares > t.filled_shares && price <= t.trigger_price
  )
}

/** Red-team P2-18: badge for a bot stopped by a TW corporate action (ex-right / unannounced reference change). */
export function corporateActionBadge(
  bot: Pick<BotItem, 'pause_reason' | 'buy_pause_reason' | 'is_paused' | 'status' | 'buy_paused'>
): { label: string; tone: 'danger' | 'warning' } | null {
  const paused = Boolean(bot.is_paused || bot.status === 'paused')
  if (paused && bot.pause_reason === 'corporate_action') return { label: '除權息暫停待確認', tone: 'danger' }
  if (bot.buy_paused && bot.buy_pause_reason === 'corporate_action') return { label: '除權息停買待確認', tone: 'warning' }
  return null
}

/** Resuming a bot (or its buys) after a corporate-action stop requires the user to confirm the new price basis. */
export function getCorporateActionResumeConfirm(
  bot: Pick<BotItem, 'symbol' | 'pause_reason' | 'buy_pause_reason' | 'corporate_action_note' | 'is_paused' | 'status' | 'buy_paused'>,
  what: 'resume' | 'buys',
  isPaper = false
): ConfirmOptions | null {
  const badge = corporateActionBadge(bot)
  if (!badge) return null
  if (what === 'resume' && bot.pause_reason !== 'corporate_action') return null
  if (what === 'buys' && bot.buy_pause_reason !== 'corporate_action') return null
  const note = (bot.corporate_action_note ?? '').trim()
  return {
    title: '確認除權息後的庫存與價位',
    message: `${bot.symbol} ${what === 'resume' ? '因除權／股數變動暫停' : '因參考價異動暫停買進'}。${
      note ? `\n${note}` : ''
    }\n\n請先確認${isPaper ? '模擬帳本' : '券商'}庫存股數與機器人的買點、停利價位正確，再恢復${what === 'resume' ? '運行' : '加碼'}。\n\n已確認無誤？`,
    confirmText: what === 'resume' ? '已確認，恢復運行' : '已確認，恢復加碼',
    tone: 'danger',
  }
}

/** Confirmation needed before pausing/resuming, or null when the toggle has no immediate money impact. */
export function getTogglePauseConfirm(
  bot: BotItem,
  targetPaused: boolean,
  currency: CurrencyType,
  isPaper = false
): ConfirmOptions | null {
  if (!targetPaused) {
    const ca = getCorporateActionResumeConfirm(bot, 'resume', isPaper)
    if (ca) return ca
  }
  if (targetPaused) {
    if (bot.total_shares <= 0 || (bot.strategy_type !== 'wide_grid' && bot.strategy_type !== 'classic_grid')) return null
    if (bot.strategy_type === 'classic_grid') {
      return {
        title: '暫停後網格高賣與自動止盈止損也會停止',
        message: `${bot.name} 目前持有 ${bot.total_shares} 股 ${bot.symbol}。\n暫停期間將撤銷／停止網格高賣套利與自動止盈／自動止損保護，價格大跌時不會自動清倉。\n\n如果只是不想再低接買進，請改用機器人詳情中的「停止加碼」。\n\n仍要完全暫停？`,
        confirmText: '完全暫停',
        tone: 'danger',
      }
    }
    return {
      title: '暫停後停利保護也會停止',
      message: `${bot.name} 目前持有 ${
        bot.custom_etf_id ? `${bot.symbol} 一籃子成分股（共 ${bot.total_shares} 股）` : `${bot.total_shares} 股 ${bot.symbol}`
      }。\n暫停期間不會執行停利與移動停利，價格大跌也不會自動出場。\n\n如果只是不想再買進，請改用機器人詳情中的「停止加碼」，停利保護會繼續運作。\n\n仍要完全暫停？`,
      confirmText: '完全暫停',
      tone: 'danger',
    }
  }
  if (bot.strategy_type === 'classic_grid' && bot.classic_grid) {
    const cg = bot.classic_grid
    if (cg.exit_active) {
      return {
        title: '恢復後將立即續行全倉退出',
        message: `${bot.name} 目前處於全倉退出狀態（持有 ${bot.total_shares} 股）。\n恢復運行後於可交易時段將立即以保護限價清倉剩餘持股。\n\n確定恢復運行？`,
        confirmText: '恢復並清倉',
        tone: 'danger',
      }
    }
    if (!bot.buy_paused && cg.initial_buy_enabled && !cg.initial_buy_done) {
      return {
        title: '恢復後可能立即送出開單底倉買單',
        message: `${bot.name} 尚未完成開單底倉買進。\n恢復運行後於可交易時段將自動依現價與格位送出底倉買進與網格掛單。\n\n確定恢復運行？`,
        confirmText: '恢復並允許買進',
        tone: 'warning',
      }
    }
    if (!isPaper && (!bot.buy_paused || bot.total_shares > 0)) {
      return {
        title: '恢復後將自動重掛普通網格委託',
        message: `${bot.name}（${bot.symbol}）恢復運行後將於可交易時段依區間 ${fmtBotPrice(bot, cg.lower_price, currency)} ~ ${fmtBotPrice(bot, cg.upper_price, currency)} 自動掛出買／賣網格限價單。\n\n確定恢復運行？`,
        confirmText: '確認恢復掛單',
        tone: 'warning',
      }
    }
  }
  const immediate = getImmediateBuyTranches(bot)
  if (immediate.length === 0 || bot.current_price == null) return null
  const cost = immediate.reduce(
    (sum, t) => sum + estimateTrancheRemainingCost(t, bot.current_price ?? 0, Boolean(bot.custom_etf_id)),
    0
  )
  return {
    title: '恢復後將立即買進',
    message: `${bot.symbol} 現價 ${fmtBotPrice(bot, bot.current_price, currency)} 已觸及第 ${immediate
      .map((t) => t.index)
      .join('、')} 批買點。\n恢復後會在可交易時段直接自動送單，預估約 ${fmtMoney(cost, currency)}。\n\n確定恢復運行？`,
    confirmText: '恢復並允許買進',
    tone: 'warning',
  }
}
