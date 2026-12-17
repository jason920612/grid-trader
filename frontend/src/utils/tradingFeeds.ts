import type { BrokerType, CashflowEntry, OrderRecord } from '../types'

export interface TradingFeeds {
  orders: OrderRecord[]
  ledger: CashflowEntry[]
  ordersFailed: boolean
  ledgerFailed: boolean
}

export const emptyTradingFeeds: TradingFeeds = {
  orders: [], ledger: [], ordersFailed: false, ledgerFailed: false,
}

type FeedUpdate =
  | { feed: 'orders'; rows: OrderRecord[] | null }
  | { feed: 'ledger'; rows: CashflowEntry[] | null }

export function updateTradingFeeds(previous: TradingFeeds, update: FeedUpdate): TradingFeeds {
  // An empty array is authoritative. A failed read keeps the last view of just that feed.
  if (update.feed === 'orders') {
    return { ...previous, orders: update.rows ?? previous.orders, ordersFailed: update.rows === null }
  }
  return { ...previous, ledger: update.rows ?? previous.ledger, ledgerFailed: update.rows === null }
}

export async function refreshTradingFeeds(
  api: {
    getOrders: (account: BrokerType) => Promise<OrderRecord[]>
    getLedger: (account: BrokerType) => Promise<CashflowEntry[]>
  },
  account: BrokerType,
  publish: (update: FeedUpdate) => void,
  includeLedger = true
) {
  async function read<T>(load: () => Promise<T[]>) {
    try {
      const rows = await load()
      return Array.isArray(rows) ? rows : null
    } catch {
      return null
    }
  }
  // Publish each feed on arrival. A slow ledger must not delay an order or its unknown-outcome alert.
  const orders = read(() => api.getOrders(account)).then(rows => publish({ feed: 'orders', rows }))
  const ledger = includeLedger && read(() => api.getLedger(account)).then(rows => publish({ feed: 'ledger', rows }))
  await Promise.allSettled([orders, ledger])
}
