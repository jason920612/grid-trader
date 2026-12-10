import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useLayoutEffect,
  useRef,
  useState,
  type ReactNode,
} from 'react'
import { createPortal } from 'react-dom'
import { AlertTriangle, Info, ShieldAlert, X } from 'lucide-react'
import { useBackHandler } from '../utils/backStack'

export interface ConfirmOptions {
  title?: string
  message: string
  confirmText?: string
  cancelText?: string
  tone?: 'danger' | 'warning' | 'primary'
}

export interface PromptOptions {
  title?: string
  message: string
  defaultValue?: string
  placeholder?: string
  inputMode?: 'text' | 'decimal' | 'numeric'
  confirmText?: string
  cancelText?: string
}

export interface AlertOptions {
  title?: string
  message: string
  confirmText?: string
}

interface AppDialogApi {
  confirm: (options: ConfirmOptions | string) => Promise<boolean>
  prompt: (options: PromptOptions) => Promise<string | null>
  alert: (options: AlertOptions | string) => Promise<void>
}

type QueueEntry =
  | {
      id: number
      kind: 'confirm'
      options: ConfirmOptions
      resolve: (val: boolean) => void
    }
  | {
      id: number
      kind: 'prompt'
      options: PromptOptions
      resolve: (val: string | null) => void
    }
  | {
      id: number
      kind: 'alert'
      options: AlertOptions
      resolve: () => void
    }

const ACCEPT_COOLDOWN_MS = 350

const AppDialogContext = createContext<AppDialogApi | null>(null)

export function AppDialogProvider({ children }: { children: ReactNode }) {
  const [queue, setQueue] = useState<QueueEntry[]>([])
  const [promptVal, setPromptVal] = useState('')
  const nextIdRef = useRef(1)
  const handledIdRef = useRef<number | null>(null)
  const lastRenderedIdRef = useRef<number | null>(null)
  const queueRef = useRef<QueueEntry[]>([])
  const openedAtRef = useRef<number>(0)
  const appShellRef = useRef<HTMLDivElement | null>(null)
  const dialogPanelRef = useRef<HTMLDivElement | null>(null)
  const inputRef = useRef<HTMLInputElement | null>(null)
  const cancelBtnRef = useRef<HTMLButtonElement | null>(null)
  const confirmBtnRef = useRef<HTMLButtonElement | null>(null)
  const previousFocusRef = useRef<HTMLElement | null>(null)

  queueRef.current = queue
  const current = queue[0] ?? null
  if (current && lastRenderedIdRef.current !== current.id) {
    lastRenderedIdRef.current = current.id
    openedAtRef.current = performance.now()
  } else if (!current) {
    lastRenderedIdRef.current = null
  }

  // P1-2: Make underlying app subtree inert & blur active trigger synchronously on layout commit
  // so keyboard Enter/Space can NEVER re-trigger an underlying submit button while a confirmation dialog is open!
  useLayoutEffect(() => {
    const shell = appShellRef.current as (HTMLDivElement & { inert?: boolean }) | null
    if (shell) {
      shell.inert = Boolean(current)
    }
    if (!current) {
      const prevEl = previousFocusRef.current
      previousFocusRef.current = null
      if (prevEl && prevEl.isConnected) {
        try {
          prevEl.focus()
        } catch {
          // ignore unfocusable element
        }
      }
      return
    }

    openedAtRef.current = performance.now()
    if (!previousFocusRef.current && document.activeElement instanceof HTMLElement) {
      previousFocusRef.current = document.activeElement
    }
    if (document.activeElement instanceof HTMLElement) {
      document.activeElement.blur()
    }
    if (current.kind === 'prompt') {
      setPromptVal(current.options.defaultValue ?? '')
    }
    const t = setTimeout(() => {
      if (current.kind === 'prompt' && inputRef.current) {
        inputRef.current.focus()
        inputRef.current.select()
      } else if (current.kind === 'confirm' && cancelBtnRef.current) {
        // Focus Cancel by default on confirm dialogs so accidental Enter never fires live orders!
        cancelBtnRef.current.focus()
      } else if (confirmBtnRef.current) {
        confirmBtnRef.current.focus()
      } else {
        dialogPanelRef.current?.focus()
      }
    }, 30)
    return () => clearTimeout(t)
  }, [current?.id])

  useEffect(() => {
    return () => {
      const shell = appShellRef.current as (HTMLDivElement & { inert?: boolean }) | null
      if (shell) shell.inert = false
      for (const entry of queueRef.current) {
        if (handledIdRef.current === entry.id) continue
        if (entry.kind === 'confirm') entry.resolve(false)
        else if (entry.kind === 'prompt') entry.resolve(null)
        else entry.resolve()
      }
    }
  }, [])

  const closeCurrent = useCallback(
    (accepted: boolean) => {
      if (!current || handledIdRef.current === current.id) return
      // P2-6: Ignore rapid accidental double-taps on Accept within 350ms of a new dialog appearing
      // (Cancel/Escape always works immediately).
      if (accepted && performance.now() - openedAtRef.current < ACCEPT_COOLDOWN_MS) {
        return
      }
      handledIdRef.current = current.id
      const captured = promptVal
      setQueue((prev) => prev.filter((item) => item.id !== current.id))
      if (current.kind === 'confirm') {
        current.resolve(accepted)
      } else if (current.kind === 'prompt') {
        current.resolve(accepted ? captured : null)
      } else {
        current.resolve()
      }
    },
    [current, promptVal]
  )

  // P2-5: Android hardware Back button cancels the topmost dialog first!
  useBackHandler(Boolean(current), () => closeCurrent(false))

  // P1-2 & P3-14: Focus trap (Tab) + IME-safe Escape cancel
  useEffect(() => {
    if (!current) return
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.repeat && (e.key === 'Enter' || e.key === ' ')) {
        e.preventDefault()
        e.stopPropagation()
        return
      }
      if (e.key === 'Escape' && !e.isComposing) {
        e.preventDefault()
        e.stopPropagation()
        closeCurrent(false)
        return
      }
      if (e.key === 'Tab' && dialogPanelRef.current) {
        const focusables = dialogPanelRef.current.querySelectorAll<HTMLElement>(
          'button:not([disabled]), input:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])'
        )
        if (focusables.length === 0) return
        const first = focusables[0]
        const last = focusables[focusables.length - 1]
        if (e.shiftKey) {
          if (document.activeElement === first || !dialogPanelRef.current.contains(document.activeElement)) {
            e.preventDefault()
            last.focus()
          }
        } else if (document.activeElement === last || !dialogPanelRef.current.contains(document.activeElement)) {
          e.preventDefault()
          first.focus()
        }
      }
    }
    window.addEventListener('keydown', onKeyDown, true)
    return () => window.removeEventListener('keydown', onKeyDown, true)
  }, [current, closeCurrent])

  const confirm = useCallback((opts: ConfirmOptions | string) => {
    const normalized: ConfirmOptions = typeof opts === 'string' ? { message: opts } : opts
    const id = nextIdRef.current++
    return new Promise<boolean>((resolve) => {
      setQueue((prev) => [...prev, { id, kind: 'confirm', options: normalized, resolve }])
    })
  }, [])

  const prompt = useCallback((opts: PromptOptions) => {
    const id = nextIdRef.current++
    return new Promise<string | null>((resolve) => {
      setQueue((prev) => [...prev, { id, kind: 'prompt', options: opts, resolve }])
    })
  }, [])

  const alert = useCallback((opts: AlertOptions | string) => {
    const normalized: AlertOptions = typeof opts === 'string' ? { message: opts } : opts
    const id = nextIdRef.current++
    return new Promise<void>((resolve) => {
      setQueue((prev) => [...prev, { id, kind: 'alert', options: normalized, resolve }])
    })
  }, [])

  const tone =
    current?.kind === 'confirm'
      ? current.options.tone ||
        (current.options.message.includes('實盤') ||
        current.options.message.includes('危險') ||
        current.options.message.includes('刪除') ||
        current.options.message.includes('清空') ||
        current.options.message.includes('強制')
          ? 'danger'
          : 'primary')
      : 'primary'

  const titleText =
    current?.options.title ||
    (current?.kind === 'prompt'
      ? '請輸入確認數值'
      : current?.kind === 'alert'
      ? '系統提示'
      : tone === 'danger'
      ? '重要操作二次確認'
      : '確認操作')

  const confirmBtnCls =
    tone === 'danger'
      ? 'bg-[#F23645] text-white hover:bg-[#FF4D5C]'
      : tone === 'warning'
      ? 'bg-amber-500 text-black hover:bg-amber-400'
      : 'bg-[#F96A24] text-white hover:bg-[#FF7A38]'

  const borderCls =
    tone === 'danger'
      ? 'border-[#F23645]/60'
      : tone === 'warning'
      ? 'border-amber-500/50'
      : 'border-[#2B2F36]'

  return (
    <AppDialogContext.Provider value={{ confirm, prompt, alert }}>
      <div ref={appShellRef} aria-hidden={Boolean(current)}>
        {children}
      </div>
      {current &&
        typeof document !== 'undefined' &&
        createPortal(
          <div
            role="dialog"
            aria-modal="true"
            className="fixed inset-0 z-[95] flex items-center justify-center bg-black/80 p-4 backdrop-blur-sm"
            onClick={() => closeCurrent(false)}
          >
            <div
              ref={dialogPanelRef}
              tabIndex={-1}
              className={`flex max-h-[85dvh] w-full max-w-md flex-col overflow-hidden rounded-2xl border ${borderCls} bg-[#121316] shadow-2xl focus:outline-none`}
              onClick={(e) => e.stopPropagation()}
            >
              {/* Header */}
              <div className="flex items-center justify-between border-b border-[#22252C] px-4 py-3">
                <div className="flex items-center gap-2">
                  {tone === 'danger' ? (
                    <ShieldAlert className="h-4 w-4 shrink-0 text-[#FF6B77]" />
                  ) : tone === 'warning' ? (
                    <AlertTriangle className="h-4 w-4 shrink-0 text-amber-400" />
                  ) : (
                    <Info className="h-4 w-4 shrink-0 text-[#F96A24]" />
                  )}
                  <h3 className="text-sm font-bold text-white">{titleText}</h3>
                </div>
                <button
                  type="button"
                  onClick={() => closeCurrent(false)}
                  className="rounded-lg p-1 text-[#848E9C] hover:bg-[#1B1D22] hover:text-white"
                  aria-label="關閉"
                >
                  <X className="h-4 w-4" />
                </button>
              </div>

              {/* Scrollable Body */}
              <div className="overflow-y-auto px-4 py-3.5 text-xs leading-relaxed text-[#EAECEF]">
                <p className="whitespace-pre-line break-words">{current.options.message}</p>
                {current.kind === 'prompt' && (
                  <input
                    ref={inputRef}
                    type="text"
                    inputMode={current.options.inputMode || 'text'}
                    value={promptVal}
                    onChange={(e) => setPromptVal(e.target.value)}
                    onKeyDown={(e) => {
                      if (e.key === 'Enter' && !e.repeat && !e.nativeEvent.isComposing) {
                        e.preventDefault()
                        closeCurrent(true)
                      }
                    }}
                    placeholder={current.options.placeholder}
                    className="mt-3 w-full rounded-xl border border-[#2B2F36] bg-[#1B1D22] px-3 py-2.5 font-mono-num text-sm text-white placeholder:text-[#5E6673] focus:border-[#F96A24] focus:outline-none"
                  />
                )}
              </div>

              {/* Sticky Footer Buttons (Large Mobile Touch Targets) */}
              <div className="flex items-center justify-end gap-2 border-t border-[#22252C] bg-[#0E1013] px-4 py-3">
                {current.kind !== 'alert' && (
                  <button
                    ref={cancelBtnRef}
                    type="button"
                    onClick={() => closeCurrent(false)}
                    className="min-h-[42px] flex-1 rounded-xl border border-[#2B2F36] bg-[#1B1D22] px-4 py-2 text-xs font-semibold text-[#EAECEF] hover:bg-[#262932] focus:outline-none focus:ring-2 focus:ring-white/30 sm:flex-none"
                  >
                    {current.options.cancelText || '取消'}
                  </button>
                )}
                <button
                  ref={confirmBtnRef}
                  type="button"
                  onClick={() => closeCurrent(true)}
                  className={`min-h-[42px] flex-1 rounded-xl px-4 py-2 text-xs font-bold transition focus:outline-none focus:ring-2 focus:ring-white/40 sm:flex-none ${confirmBtnCls}`}
                >
                  {current.options.confirmText || (current.kind === 'alert' ? '我知道了' : '確認')}
                </button>
              </div>
            </div>
          </div>,
          document.body
        )}
    </AppDialogContext.Provider>
  )
}

export function useAppDialog(): AppDialogApi {
  const ctx = useContext(AppDialogContext)
  if (!ctx) {
    throw new Error('useAppDialog must be used within AppDialogProvider')
  }
  return ctx
}
