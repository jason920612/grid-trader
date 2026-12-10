import { useEffect, useRef } from 'react'

interface BackEntry {
  id: number
  dismiss: () => void
}

let nextBackId = 1
const backStack: BackEntry[] = []

/**
 * LIFO registry for topmost modals/dialogs so Android hardware Back ALWAYS
 * cancels the active confirmation dialog or overlay before closing parent
 * modals, navigating routes, or minimizing the app.
 */
export function useBackHandler(active: boolean, onDismiss: () => void): void {
  const dismissRef = useRef(onDismiss)
  dismissRef.current = onDismiss

  useEffect(() => {
    if (!active) return
    const id = nextBackId++
    const entry: BackEntry = {
      id,
      dismiss: () => dismissRef.current(),
    }
    backStack.push(entry)
    return () => {
      const idx = backStack.findIndex((e) => e.id === id)
      if (idx >= 0) {
        backStack.splice(idx, 1)
      }
    }
  }, [active])
}

/** Dismiss the topmost registered overlay if any. Returns true if handled. */
export function popTopBackHandler(): boolean {
  const top = backStack[backStack.length - 1]
  if (!top) return false
  top.dismiss()
  return true
}
