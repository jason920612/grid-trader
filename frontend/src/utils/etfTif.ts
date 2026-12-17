import type { CustomETFTradePreview, MarketSessionInfo, TifType } from '../types'

type TradingSession = Pick<MarketSessionInfo, 'is_rth' | 'can_execute_rth_now' | 'is_preopen_auction' | 'is_closing_auction'>
type Plan = Pick<CustomETFTradePreview, 'executable_legs_count' | 'legs' | 'will_queue_for_open'>

const boardLot = (shares: number) => Number.isSafeInteger(shares) && shares > 0 && shares % 1000 === 0

export const twEtfQueueHint = '台股預約委託選 ROD 於 08:30 起掛單，整股 IOC／FOK 排隊至 09:00 開盤後送出。'

export function etfQueuePlan(tif: TifType, requested: boolean, preopen?: boolean,
  preview?: Pick<CustomETFTradePreview, 'tif' | 'will_queue_for_open' | 'scheduled_open_tw'> | null, nextOpen?: string) {
  const immediate = tif === 'IOC' || tif === 'FOK'
  const plan = preview?.tif === tif ? preview : null
  const willQueueForOpen = requested || Boolean(plan?.will_queue_for_open || (preopen && immediate))
  const scheduled = plan?.scheduled_open_tw || (preopen ? '今日' : nextOpen)
  if (!immediate && tif !== 'ROD') return { willQueueForOpen, immediate, opening: scheduled || '下次美股開盤' }
  const time = immediate ? '09:00' : '08:30'
  const opening = scheduled && /\d{2}:\d{2}/.test(scheduled)
    ? scheduled.replace(/08:30|09:00/, time) : `${scheduled || '次一交易日'} ${time}`
  return { willQueueForOpen, immediate, opening }
}

export function etfTifOptions(isTw: boolean, session?: TradingSession, plan?: Plan | null, requestedQueue = false,
  selected?: TifType): TifType[] {
  if (!isTw) return ['DAY', 'ATC']
  // Missing eligibility is temporary. Keep the selected button and the next
  // preview request in sync without offering a new unverified IOC/FOK choice.
  if (!plan) return selected === 'IOC' || selected === 'FOK' ? ['ROD', selected] : ['ROD']
  const scheduled = requestedQueue || session?.is_preopen_auction || plan?.will_queue_for_open
  if (session?.is_closing_auction ||
    (!scheduled && (!session?.is_rth || !session.can_execute_rth_now))) return ['ROD']

  // The backend sizes IOC/FOK in lots. Do not let that resize an odd-lot
  // ROD basket just because its aggregate share count is a multiple of 1000.
  const legs = plan.legs.filter(l => l.action !== 'HOLD' && l.planned_shares !== 0)
  const eligible = legs.length > 0 && legs.length === plan.executable_legs_count && legs.every(leg =>
    boardLot(leg.planned_shares) && (!leg.tw_legs?.length ||
      (leg.tw_legs.every(part => part.order_lot !== 'IntradayOdd' && boardLot(part.quantity)) &&
        leg.tw_legs.reduce((sum, part) => sum + part.quantity, 0) === leg.planned_shares)))
  return eligible ? ['ROD', 'IOC', 'FOK'] : ['ROD']
}
