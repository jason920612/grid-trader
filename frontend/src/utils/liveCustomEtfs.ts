import { useSyncExternalStore } from 'react'

/**
 * Single source of truth for "may we still call /api/custom-etfs/{id}/kbars|preview?".
 *
 * An id is requestable only when it is in the newest applied dashboard of the account on screen, has not been
 * deleted from this tab, and no DELETE for it is in flight. Charts and trade tickets subscribe to it, so a deletion
 * or account switch cancels their timers and in-flight requests at once instead of after the next dashboard refresh.
 */
interface LiveSnapshot {
  accountId: string
  ids: ReadonlySet<string>
  syncedAt: number
}

/** Dashboard polls every 30s while visible; past this age (sleep, lost connection) the ETF list is not trusted. */
const SNAPSHOT_MAX_AGE_MS = 45_000

let snapshot: LiveSnapshot | null = null
const deleting = new Set<string>()
const deleted = new Set<string>()
const listeners = new Set<() => void>()

const keyOf = (accountId: string, etfId: string) => `${accountId}:${etfId}`
const emit = () => listeners.forEach((fn) => fn())

/** Call right before applying a dashboard to state, with that dashboard's own account and ETF list. */
export function publishLiveCustomEtfs(
  accountId: string,
  etfs: readonly { id: string }[],
  now = Date.now()
): void {
  snapshot = { accountId, ids: new Set(etfs.map((e) => e.id)), syncedAt: now }
  emit()
}

export function resetLiveCustomEtfs(): void {
  snapshot = null
  deleting.clear()
  deleted.clear()
  emit()
}

export function beginCustomEtfDelete(accountId: string, etfId: string): void {
  deleting.add(keyOf(accountId, etfId))
  emit()
}

/** `succeeded=false` makes the ETF requestable again if the newest dashboard still lists it. */
export function endCustomEtfDelete(accountId: string, etfId: string, succeeded: boolean): void {
  const key = keyOf(accountId, etfId)
  if (succeeded) deleted.add(key)
  deleting.delete(key)
  emit()
}

/** Drops ETFs deleted from this tab, so a dashboard requested before the DELETE cannot bring them back. */
export function withoutDeletedCustomEtfs<T>(
  accountId: string,
  rows: T[],
  idOf: (row: T) => string | null | undefined
): T[] {
  if (deleted.size === 0) return rows
  return rows.filter((row) => {
    const id = idOf(row)
    return !id || !deleted.has(keyOf(accountId, id))
  })
}

export function isCustomEtfRequestable(accountId: string, etfId: string): boolean {
  const key = keyOf(accountId, etfId)
  return Boolean(
    snapshot &&
      snapshot.accountId === accountId &&
      snapshot.ids.has(etfId) &&
      !deleting.has(key) &&
      !deleted.has(key)
  )
}

/** Guards unattended timers: after sleep or a lost connection, wait for the reconnect refresh before polling. */
export function isCustomEtfListFresh(now = Date.now()): boolean {
  return Boolean(snapshot && now - snapshot.syncedAt <= SNAPSHOT_MAX_AGE_MS)
}

function subscribe(fn: () => void): () => void {
  listeners.add(fn)
  return () => {
    listeners.delete(fn)
  }
}

export function useCustomEtfRequestable(accountId: string, etfId: string): boolean {
  return useSyncExternalStore(subscribe, () => isCustomEtfRequestable(accountId, etfId))
}
