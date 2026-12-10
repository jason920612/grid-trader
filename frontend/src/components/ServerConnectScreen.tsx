import { useState } from 'react'
import {
  CheckCircle2,
  ChevronDown,
  ChevronUp,
  Globe,
  Link2,
  Lock,
  RefreshCw,
  Server,
  ShieldCheck,
  Trash2,
  WifiOff,
  X,
} from 'lucide-react'
import {
  getSavedServerHistory,
  getServerUrl,
  isNativeApp,
  removeServerFromHistory,
  setSavedSessionToken,
  setServerUrl,
  testServerConnection,
} from '../api'

interface ServerConnectScreenProps {
  reason?: 'first_run' | 'unreachable' | 'switch'
  onConnected: () => Promise<void>
  onCancel?: () => void
}

export function ServerConnectScreen({
  reason = 'first_run',
  onConnected,
  onCancel,
}: ServerConnectScreenProps) {
  const [urlInput, setUrlInput] = useState(() => getServerUrl())
  // P1-05: Never prefill previous server's PIN into ServerConnectScreen!
  const [pinInput, setPinInput] = useState('')
  const [history, setHistory] = useState<string[]>(() => getSavedServerHistory())
  const [testing, setTesting] = useState(false)
  const [errorMsg, setErrorMsg] = useState('')
  const [okMsg, setOkMsg] = useState('')
  const [guideOpen, setGuideOpen] = useState(reason === 'first_run')

  const handleConnect = async (overrideUrl?: string) => {
    const target = (overrideUrl ?? urlInput).trim()
    if (!target) {
      setErrorMsg('請輸入你的 GridTrader 伺服器網址（例如 https://xxx.trycloudflare.com）')
      return
    }
    setTesting(true)
    setErrorMsg('')
    setOkMsg('')
    try {
      const res = await testServerConnection(target, pinInput)
      if (!res.ok) {
        setErrorMsg(res.error || '連線失敗，請檢查網址與伺服器狀態')
        return
      }
      setServerUrl(res.normalizedUrl)
      if (res.sessionToken) {
        setSavedSessionToken(res.sessionToken)
      }
      setPinInput('')
      setUrlInput(res.normalizedUrl)
      setHistory(getSavedServerHistory())
      setOkMsg('連線成功！正在載入交易終端...')
      await onConnected()
    } finally {
      setTesting(false)
    }
  }

  const handleUseSameOrigin = async () => {
    setServerUrl('')
    setOkMsg('已切回目前網頁伺服器...')
    await onConnected()
  }

  return (
    <div className="pt-safe pb-safe flex min-h-screen flex-col items-center justify-center bg-[#08090B] px-4 py-8 text-[#EAECEF]">
      <div className="w-full max-w-md space-y-4">
        {/* Brand Header */}
        <div className="flex items-center justify-between">
          <div className="flex items-center gap-2.5">
            <img src="/icon-192.png" alt="GridTrader" className="h-10 w-10 rounded-xl shadow-lg" />
            <div>
              <h1 className="text-lg font-bold tracking-tight text-white">
                Grid<span className="text-[#F96A24]">Trader</span>
              </h1>
              <p className="text-[11px] text-[#848E9C]">美股／台股寬網格 · 獨立 Android App</p>
            </div>
          </div>
          {onCancel && (
            <button
              type="button"
              onClick={onCancel}
              className="rounded-lg bg-[#1B1D22] p-2 text-[#848E9C] hover:text-white"
            >
              <X className="h-4 w-4" />
            </button>
          )}
        </div>

        {/* Status Alert if Unreachable */}
        {reason === 'unreachable' && (
          <div className="flex items-start gap-2.5 rounded-xl border border-[#F23645]/35 bg-[#F23645]/10 p-3 text-xs text-[#EAECEF]">
            <WifiOff className="mt-0.5 h-4 w-4 shrink-0 text-[#F23645]" />
            <div>
              <div className="font-bold text-[#F23645]">目前無法連上後端伺服器</div>
              <p className="mt-0.5 text-[11px] text-[#B7BDC6]">
                請確認電腦已執行 <code className="text-amber-300">start-public-tunnel.bat</code>{' '}
                ，或貼上最新 Cloudflare Tunnel / VPS 的 HTTPS 網址。
              </p>
            </div>
          </div>
        )}

        {/* Main Connection Card */}
        <div className="space-y-4 rounded-2xl border border-[#22252C] bg-[#121316] p-5 shadow-2xl">
          <div className="flex items-center gap-2 text-xs font-semibold text-white">
            <Globe className="h-4 w-4 text-[#F96A24]" />
            遠端 HTTPS 主機連線（手機免裝 Tailscale）
          </div>

          <div className="space-y-3">
            <label className="block text-xs">
              <span className="text-[#848E9C]">伺服器網址（Cloudflare Tunnel / 雲端 VPS / 區網）</span>
              <div className="relative mt-1.5">
                <Link2 className="pointer-events-none absolute left-3 top-1/2 h-4 w-4 -translate-y-1/2 text-[#5E6673]" />
                <input
                  type="url"
                  inputMode="url"
                  autoCapitalize="none"
                  autoCorrect="off"
                  value={urlInput}
                  onChange={(e) => setUrlInput(e.target.value)}
                  onKeyDown={(e) => e.key === 'Enter' && handleConnect()}
                  placeholder="https://xxxx.trycloudflare.com"
                  className="w-full rounded-xl border border-[#2B2F36] bg-[#1B1D22] py-2.5 pl-9 pr-3 font-mono-num text-xs text-white placeholder-[#5E6673] focus:border-[#F96A24] focus:outline-none"
                />
              </div>
            </label>

            <label className="block text-xs">
              <span className="flex items-center gap-1 text-[#848E9C]">
                <Lock className="h-3 w-3 text-[#F96A24]" /> 存取 PIN 碼（若後端已啟用 PIN 鎖）
              </span>
              <input
                type="password"
                value={pinInput}
                onChange={(e) => setPinInput(e.target.value)}
                onKeyDown={(e) => e.key === 'Enter' && handleConnect()}
                placeholder="未設定可留空"
                className="mt-1.5 w-full rounded-xl border border-[#2B2F36] bg-[#1B1D22] px-3.5 py-2.5 font-mono-num text-xs text-white placeholder-[#5E6673] focus:border-[#F96A24] focus:outline-none"
              />
            </label>
          </div>

          {errorMsg && (
            <div className="rounded-lg border border-[#F23645]/35 bg-[#F23645]/10 px-3 py-2 text-[11px] text-[#F23645]">
              {errorMsg}
            </div>
          )}

          {okMsg && (
            <div className="flex items-center gap-1.5 rounded-lg border border-[#00B578]/35 bg-[#00B578]/10 px-3 py-2 text-[11px] text-[#00B578]">
              <CheckCircle2 className="h-3.5 w-3.5 shrink-0" />
              <span>{okMsg}</span>
            </div>
          )}

          <button
            type="button"
            disabled={testing}
            onClick={() => handleConnect()}
            className="flex w-full items-center justify-center gap-2 rounded-xl bg-[#F96A24] py-3 text-sm font-bold text-white transition hover:bg-[#FF7A38] disabled:opacity-50"
          >
            {testing ? (
              <>
                <RefreshCw className="h-4 w-4 animate-spin" /> 正在測試連線...
              </>
            ) : (
              <>
                <Server className="h-4 w-4" /> 測試並連線進入終端
              </>
            )}
          </button>

          {!isNativeApp() && getServerUrl() && (
            <button
              type="button"
              onClick={handleUseSameOrigin}
              className="w-full rounded-xl border border-[#2B2F36] bg-[#1B1D22] py-2 text-xs text-[#B7BDC6] hover:text-white"
            >
              切回目前瀏覽器同源伺服器
            </button>
          )}

          {/* Saved History */}
          {history.length > 0 && (
            <div className="space-y-1.5 border-t border-[#22252C] pt-3">
              <div className="text-[11px] font-medium text-[#848E9C]">最近連線主機（點擊一鍵切換）</div>
              <div className="space-y-1.5">
                {history.map((u) => (
                  <div
                    key={u}
                    className="flex items-center justify-between gap-2 rounded-lg border border-[#22252C] bg-[#16181D] px-2.5 py-2"
                  >
                    <button
                      type="button"
                      onClick={() => {
                        setUrlInput(u)
                        handleConnect(u)
                      }}
                      className="min-w-0 flex-1 truncate text-left font-mono-num text-[11px] text-[#EAECEF] hover:text-[#F96A24]"
                    >
                      {u}
                    </button>
                    <button
                      type="button"
                      onClick={() => setHistory(removeServerFromHistory(u))}
                      className="p-1 text-[#5E6673] hover:text-[#F23645]"
                      title="移除紀錄"
                    >
                      <Trash2 className="h-3.5 w-3.5" />
                    </button>
                  </div>
                ))}
              </div>
            </div>
          )}
        </div>

        {/* Collapsible Setup Guide */}
        <div className="rounded-2xl border border-[#22252C] bg-[#121316]">
          <button
            type="button"
            onClick={() => setGuideOpen((v) => !v)}
            className="flex w-full items-center justify-between px-4 py-3 text-xs font-semibold text-[#B7BDC6]"
          >
            <span className="flex items-center gap-1.5">
              <ShieldCheck className="h-4 w-4 text-[#00B578]" />
              免 Tailscale 連線設定（Cloudflare Tunnel）
            </span>
            {guideOpen ? <ChevronUp className="h-4 w-4" /> : <ChevronDown className="h-4 w-4" />}
          </button>
          {guideOpen && (
            <ol className="list-decimal space-y-1.5 border-t border-[#1E2128] px-8 py-3 text-[11px] leading-relaxed text-[#848E9C]">
              <li>
                先在電腦版 GridTrader 右上角「設定」設定一組{' '}
                <strong className="text-white">4–8 碼 PIN 碼鎖</strong>（保護公網存取安全）。
              </li>
              <li>
                在電腦執行 <code className="text-[#F96A24]">grid-trader\start-public-tunnel.bat</code>
                （使用本機已安裝的 <code className="text-sky-300">cloudflared</code> 建立加密 HTTPS 通道）。
              </li>
              <li>
                將視窗顯示的 <code className="text-emerald-400">https://xxxx.trycloudflare.com</code>（或你綁定的固定網域／VPS 網址）貼到上方欄位即可隨時 4G/5G 連線。
              </li>
              <li>
                若與電腦在同一個家裡 Wi-Fi，亦可直接填區網 IP（如{' '}
                <code className="text-slate-300">http://192.168.x.x:8000</code>）。
              </li>
            </ol>
          )}
        </div>
      </div>
    </div>
  )
}
