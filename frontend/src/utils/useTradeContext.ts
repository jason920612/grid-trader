import { useLayoutEffect, useMemo, useRef } from 'react'
import { getSelectedAccountId, getServerUrl } from '../api.ts'
import type { BrokerType } from '../types'

interface Ticket {
  account: BrokerType
  server: string
  signature: string
  ready: boolean
}

export function isCurrentTicket(ticket: Ticket, current: Ticket | null) {
  return ticket.ready && current === ticket && getSelectedAccountId() === ticket.account &&
    getServerUrl() === ticket.server
}

// The dialog promise can outlive a panel or its preview. Compare against
// the latest committed ticket, including a switch away and back.
export function useTradeContext(account: BrokerType, signature: string, ready: boolean, notify: (message: string) => void) {
  const server = getServerUrl()
  const ticket = useMemo(() => ({ account, server, signature, ready }), [account, server, signature, ready])
  const current = useRef<typeof ticket | null>(null)
  useLayoutEffect(() => {
    current.current = ticket
    return () => { current.current = null }
  }, [ticket])
  return function isStillValidContext() {
    if (isCurrentTicket(ticket, current.current)) return true
    notify('帳號或交易條件已變更，本次未送出。請核對最新試算再確認。')
    return false
  }
}
