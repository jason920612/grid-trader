import { useRef, useState } from 'react'
import {
  Copy,
  Database as DbIcon,
  Globe,
  KeyRound,
  Lock,
  Palette,
  Radio,
  RefreshCw,
  Save,
  Send,
  Smartphone,
  Wifi,
  X,
} from 'lucide-react'
import { api, getServerUrl, isNativeApp, setSavedPin } from '../api'
import { useAppDialog } from './AppDialogProvider'
import type {
  AccountInfo,
  AccountSummary,
  AntiDefaultGuardStatus,
  AppSettings,
  BrokerStatus,
  BrokerType,
  ColorScheme,
  SettingsPatchPayload,
} from '../types'
import {
  accountCurrency,
  fmtBytes,
  fmtMoney,
  isPaperAccount,
  isTwAccount,
} from '../utils/format'

interface SettingsModalProps {
  settings: AppSettings
  broker: BrokerStatus
  account?: AccountInfo
  accounts?: AccountSummary[]
  antiDefaultGuard?: AntiDefaultGuardStatus
  onClose: () => void
  onRefresh: () => Promise<void>
  onNotify: (msg: string) => void
  onOpenServerConnect?: () => void
  onPinChanged?: () => void
}

export function SettingsModal({
  settings,
  broker,
  account,
  accounts = [],
  antiDefaultGuard,
  onClose,
  onRefresh,
  onNotify,
  onOpenServerConnect,
  onPinChanged,
}: SettingsModalProps) {
  const dialog = useAppDialog()
  // P2-3: Freeze baseline settings snapshot at modal mount so background WS refreshes
  // from another device never cause untouched fields to appear "modified" and revert!
  const initialSettingsRef = useRef<AppSettings>(settings)
  const acctId = account?.account_id || settings.broker_type
  const isTw = isTwAccount(acctId)
  const isPaper = isPaperAccount(acctId)
  const ccy = account?.currency || accountCurrency(acctId)
  const acctDefaultLabel =
    acctId === 'shioaji_live'
      ? '永豐美股實盤'
      : acctId === 'shioaji_sim'
      ? '永豐美股模擬'
      : acctId === 'shioaji_tw_live'
      ? '永豐台股實盤'
      : acctId === 'shioaji_tw_sim'
      ? '永豐台股模擬'
      : acctId === 'paper_tw'
      ? '台股紙上模擬'
      : acctId === 'ibkr'
      ? 'IBKR 美股'
      : '美股紙上模擬'
  const acctDisplayLabel = account?.label || settings.account_label || acctDefaultLabel
  const isShioajiAccount =
    acctId === 'shioaji_sim' ||
    acctId === 'shioaji_live' ||
    acctId === 'shioaji_tw_sim' ||
    acctId === 'shioaji_tw_live'
  const copyPeerMap: Partial<Record<BrokerType, { peer: BrokerType; label: string }>> = {
    shioaji_tw_sim: { peer: 'shioaji_sim', label: '永豐美股模擬' },
    shioaji_sim: { peer: 'shioaji_tw_sim', label: '永豐台股模擬' },
    shioaji_tw_live: { peer: 'shioaji_live', label: '永豐美股實盤' },
    shioaji_live: { peer: 'shioaji_tw_live', label: '永豐台股實盤' },
  }
  const copyPeer = copyPeerMap[acctId] || null
  const shioajiAcctIds: BrokerType[] = ['shioaji_live', 'shioaji_tw_live', 'shioaji_sim', 'shioaji_tw_sim']
  const sameTierPeerSummary = copyPeer ? accounts.find((a) => a.account_id === copyPeer.peer) : null
  const sameTierHasCreds = Boolean(sameTierPeerSummary?.has_credentials)
  const crossTierSource =
    isShioajiAccount && !sameTierHasCreds
      ? accounts.find(
          (a) =>
            a.account_id !== acctId &&
            a.account_id !== copyPeer?.peer &&
            shioajiAcctIds.includes(a.account_id) &&
            a.has_credentials
        ) || null
      : null

  const [accountLabel, setAccountLabel] = useState(settings.account_label || '')
  const [colorScheme, setColorScheme] = useState<ColorScheme>(settings.color_scheme)
  const [feeRate, setFeeRate] = useState(settings.fee_rate_pct)
  const [monthlyCap, setMonthlyCap] = useState(settings.monthly_fee_cap_usd)
  const [overflowFeeRate, setOverflowFeeRate] = useState(settings.overflow_fee_rate_pct ?? 1.0)
  const [overflowMinFee, setOverflowMinFee] = useState(settings.overflow_min_fee_usd ?? 0.0)
  const [twFeeDiscount, setTwFeeDiscount] = useState(settings.tw_fee_discount ?? 0.2)
  const [twOddMinFee, setTwOddMinFee] = useState(settings.tw_odd_lot_min_fee_twd ?? 1.0)
  const [twCommonMinFee, setTwCommonMinFee] = useState(settings.tw_common_lot_min_fee_twd ?? 20.0)
  const [twStockTaxPct, setTwStockTaxPct] = useState(settings.tw_stock_tax_rate_pct ?? 0.3)
  const [twEtfTaxPct, setTwEtfTaxPct] = useState(settings.tw_etf_tax_rate_pct ?? 0.1)
  const [copyingCreds, setCopyingCreds] = useState(false)
  const credsActionInFlightRef = useRef(false)
  const [openBufferMin, setOpenBufferMin] = useState(settings.open_buffer_minutes ?? 2)
  const [maxGapChasePct, setMaxGapChasePct] = useState(settings.max_buy_gap_chase_pct ?? 2.0)
  const [maxSellGapDropPct, setMaxSellGapDropPct] = useState(settings.max_sell_gap_drop_pct ?? 2.0)
  const [protectSellAvgCost, setProtectSellAvgCost] = useState(settings.protect_sell_avg_cost ?? true)
  const [enforceRthPaper, setEnforceRthPaper] = useState(settings.enforce_rth_in_paper ?? false)
  const [proximityStagePct, setProximityStagePct] = useState(settings.proximity_stage_pct ?? 0.8)
  const [proximityWithdrawPct, setProximityWithdrawPct] = useState(settings.proximity_withdraw_pct ?? 2.0)
  const [approachAlertPct, setApproachAlertPct] = useState(settings.approach_alert_pct ?? 2.5)
  const [reconcileIntervalMin, setReconcileIntervalMin] = useState(
    settings.reconcile_interval_minutes ?? 5
  )
  const [cashToleranceUsd, setCashToleranceUsd] = useState(
    settings.cash_reconcile_tolerance_usd ?? 1.0
  )
  const [autoSyncCash, setAutoSyncCash] = useState(settings.auto_sync_broker_cash ?? false)
  const [strictLiveBalanceCheck, setStrictLiveBalanceCheck] = useState(
    settings.strict_live_balance_check ?? true
  )
  const [blockBuyOnCashMismatch, setBlockBuyOnCashMismatch] = useState(
    settings.block_buy_on_cash_mismatch ?? true
  )
  const [protectActiveBotReserve, setProtectActiveBotReserve] = useState(
    settings.protect_active_bot_reserve ?? true
  )
  const [buyCashBufferPct, setBuyCashBufferPct] = useState(settings.buy_cash_buffer_pct ?? 0.0)

  // P2-12: NEVER prefill masked "••••••••" bullets into secret inputs!
  const hasApiKey = Boolean(settings.shioaji_api_key)
  const hasSecretKey = Boolean(settings.shioaji_secret_key)
  const hasCaPath = Boolean(settings.shioaji_ca_path)
  const hasCaPass = Boolean(settings.shioaji_ca_password)
  const hasPersonId = Boolean(settings.shioaji_person_id)
  const hasTgToken = Boolean(settings.telegram_bot_token)

  const [apiKey, setApiKey] = useState('')
  const [secretKey, setSecretKey] = useState('')
  const [caPath, setCaPath] = useState('')
  const [caPass, setCaPass] = useState('')
  const [personId, setPersonId] = useState('')
  const [clearBrokerCreds, setClearBrokerCreds] = useState(false)

  const [tgToken, setTgToken] = useState('')
  const [tgChat, setTgChat] = useState(settings.telegram_chat_id)
  const [pin, setPin] = useState('')
  const [clearPin, setClearPin] = useState(false)

  const [saving, setSaving] = useState(false)
  const [resettingPaper, setResettingPaper] = useState(false)
  const [reconnecting, setReconnecting] = useState(false)
  const [testingTg, setTestingTg] = useState(false)

  const handleCopyCreds = async (
    sourceId: BrokerType,
    sourceLabel: string,
    isCrossTier: boolean
  ) => {
    if (copyingCreds || credsActionInFlightRef.current) return
    credsActionInFlightRef.current = true
    try {
      await _handleCopyCredsInner(sourceId, sourceLabel, isCrossTier)
    } finally {
      credsActionInFlightRef.current = false
    }
  }

  const _handleCopyCredsInner = async (
    sourceId: BrokerType,
    sourceLabel: string,
    isCrossTier: boolean
  ) => {
    const okCopy = await dialog.confirm({
      title: isCrossTier ? '🔴 帶入永豐實盤／跨環境憑證確認' : '帶入永豐憑證確認',
      message: isCrossTier
        ? `確定從【${sourceLabel}】帶入永豐 API Key／Secret／CA 憑證至【${acctDisplayLabel}】？\n\n說明：永豐證券同一組 API Key 與 CA 憑證可同時登入模擬與實盤環境；帶入後將自動以【${acctDisplayLabel}】專屬模式重新連線${acctId.includes('live') ? '並嘗試讀取銀行交割戶餘額' : '（模擬環境，不讀取真實交割戶）'}。`
        : `確定從【${sourceLabel}】複製永豐 API Key／Secret／CA 憑證至【${acctDisplayLabel}】？（同為${acctId.includes('live') ? '實盤' : '模擬'}環境）`,
      confirmText: isCrossTier ? '確認帶入並連線' : '確認帶入並連線',
      tone: acctId.includes('live') || isCrossTier ? 'danger' : 'primary',
    })
    if (!okCopy) {
      return
    }
    setCopyingCreds(true)
    try {
      const res = await api.copyShioajiCredentials(sourceId, acctId, isCrossTier)
      try {
        await api.reconnectBroker(acctId)
      } catch {
        // reconnect errors surface in broker status card
      }
      await onRefresh()
      onNotify(
        `已從【${sourceLabel}】帶入 ${res.copied_fields.length} 項憑證並嘗試連線【${acctDisplayLabel}】`
      )
    } catch (e) {
      onNotify(`帶入憑證失敗：${(e as Error).message}`)
    } finally {
      setCopyingCreds(false)
    }
  }

  const handleReconnect = async () => {
    setReconnecting(true)
    try {
      await api.reconnectBroker(acctId)
      await onRefresh()
      onNotify(`已重新嘗試連線【${acctDisplayLabel}】券商介面`)
    } catch (e) {
      onNotify(`重新連線失敗：${(e as Error).message}`)
    } finally {
      setReconnecting(false)
    }
  }

  const handleResetPaper = async () => {
    if (resettingPaper || credsActionInFlightRef.current) return
    credsActionInFlightRef.current = true
    try {
      await _handleResetPaperInner()
    } finally {
      credsActionInFlightRef.current = false
    }
  }

  const _handleResetPaperInner = async () => {
    const okReset = await dialog.confirm({
      title: '清空紙上模擬帳本',
      message:
        '確定要清空紙上模擬 (Paper) 測試帳本？這將僅刪除紙上模擬帳號的機器人、持倉、排隊補償單與委託紀錄並重置模擬資金池，完全不會影響永豐模擬／實盤／IBKR 帳號。',
      confirmText: '確認清空模擬盤',
      tone: 'danger',
    })
    if (!okReset) {
      return
    }
    setResettingPaper(true)
    try {
      const res = await api.resetPaperSandbox(acctId)
      await onRefresh()
      onNotify(res.message || '已清空模擬盤測試資料')
    } catch (e) {
      onNotify(`清空失敗：${(e as Error).message}`)
    } finally {
      setResettingPaper(false)
    }
  }

  const handleSave = async () => {
    // P2-3 / P2-11: Diff strictly against initialSettingsRef (captured on mount) so concurrent updates aren't clobbered!
    const base = initialSettingsRef.current
    const patch: SettingsPatchPayload = {}
    if (accountLabel.trim() !== (base.account_label || '').trim()) {
      patch.account_label = accountLabel.trim()
    }
    if (colorScheme !== base.color_scheme) patch.color_scheme = colorScheme
    if (feeRate !== base.fee_rate_pct) patch.fee_rate_pct = feeRate
    if (monthlyCap !== base.monthly_fee_cap_usd) patch.monthly_fee_cap_usd = monthlyCap
    if (overflowFeeRate !== (base.overflow_fee_rate_pct ?? 1.0))
      patch.overflow_fee_rate_pct = overflowFeeRate
    if (overflowMinFee !== (base.overflow_min_fee_usd ?? 0.0))
      patch.overflow_min_fee_usd = overflowMinFee
    if (twFeeDiscount !== (base.tw_fee_discount ?? 0.2)) patch.tw_fee_discount = twFeeDiscount
    if (twOddMinFee !== (base.tw_odd_lot_min_fee_twd ?? 1.0))
      patch.tw_odd_lot_min_fee_twd = twOddMinFee
    if (twCommonMinFee !== (base.tw_common_lot_min_fee_twd ?? 20.0))
      patch.tw_common_lot_min_fee_twd = twCommonMinFee
    if (twStockTaxPct !== (base.tw_stock_tax_rate_pct ?? 0.3))
      patch.tw_stock_tax_rate_pct = twStockTaxPct
    if (twEtfTaxPct !== (base.tw_etf_tax_rate_pct ?? 0.1))
      patch.tw_etf_tax_rate_pct = twEtfTaxPct
    if (openBufferMin !== (base.open_buffer_minutes ?? 2))
      patch.open_buffer_minutes = openBufferMin
    if (maxGapChasePct !== (base.max_buy_gap_chase_pct ?? 2.0))
      patch.max_buy_gap_chase_pct = maxGapChasePct
    if (maxSellGapDropPct !== (base.max_sell_gap_drop_pct ?? 2.0))
      patch.max_sell_gap_drop_pct = maxSellGapDropPct
    if (protectSellAvgCost !== (base.protect_sell_avg_cost ?? true))
      patch.protect_sell_avg_cost = protectSellAvgCost
    if (enforceRthPaper !== (base.enforce_rth_in_paper ?? false))
      patch.enforce_rth_in_paper = enforceRthPaper
    if (proximityStagePct !== (base.proximity_stage_pct ?? 0.8))
      patch.proximity_stage_pct = proximityStagePct
    if (proximityWithdrawPct !== (base.proximity_withdraw_pct ?? 2.0))
      patch.proximity_withdraw_pct = proximityWithdrawPct
    if (approachAlertPct !== (base.approach_alert_pct ?? 2.5))
      patch.approach_alert_pct = approachAlertPct
    if (reconcileIntervalMin !== (base.reconcile_interval_minutes ?? 5))
      patch.reconcile_interval_minutes = reconcileIntervalMin
    if (cashToleranceUsd !== (base.cash_reconcile_tolerance_usd ?? 1.0))
      patch.cash_reconcile_tolerance_usd = cashToleranceUsd
    if (autoSyncCash !== (base.auto_sync_broker_cash ?? false))
      patch.auto_sync_broker_cash = autoSyncCash
    if (strictLiveBalanceCheck !== (base.strict_live_balance_check ?? true))
      patch.strict_live_balance_check = strictLiveBalanceCheck
    if (blockBuyOnCashMismatch !== (base.block_buy_on_cash_mismatch ?? true))
      patch.block_buy_on_cash_mismatch = blockBuyOnCashMismatch
    if (protectActiveBotReserve !== (base.protect_active_bot_reserve ?? true))
      patch.protect_active_bot_reserve = protectActiveBotReserve
    const safeBufPct = Number.isFinite(buyCashBufferPct)
      ? Math.min(Math.max(buyCashBufferPct, 0), 20)
      : 0
    if (safeBufPct !== (base.buy_cash_buffer_pct ?? 0.0))
      patch.buy_cash_buffer_pct = safeBufPct

    if (clearBrokerCreds && isShioajiAccount) {
      patch.shioaji_api_key = ''
      patch.shioaji_secret_key = ''
      patch.shioaji_ca_path = ''
      patch.shioaji_ca_password = ''
      patch.shioaji_person_id = ''
    } else {
      if (apiKey.trim()) patch.shioaji_api_key = apiKey.trim()
      if (secretKey.trim()) patch.shioaji_secret_key = secretKey.trim()
      if (caPath.trim()) patch.shioaji_ca_path = caPath.trim()
      if (caPass.trim()) patch.shioaji_ca_password = caPass.trim()
      if (personId.trim()) patch.shioaji_person_id = personId.trim()
    }
    if (tgToken.trim()) patch.telegram_bot_token = tgToken.trim()
    if (tgChat !== base.telegram_chat_id) patch.telegram_chat_id = tgChat

    if (clearPin) {
      patch.access_pin = ''
    } else if (pin.trim()) {
      if (pin.trim().length < 8) {
        onNotify('存取 PIN 碼長度至少需 8 碼以上（建議英數混合）')
        return
      }
      patch.access_pin = pin.trim()
    }

    if (Object.keys(patch).length === 0) {
      onClose()
      return
    }

    setSaving(true)
    try {
      await api.updateSettings(patch, acctId)
      if (clearPin) {
        setSavedPin('')
        onPinChanged?.()
      } else if (pin.trim()) {
        // P1-05: api.updateSettings already stored the newly issued X-Session-Token; never persist plaintext PIN!
        onPinChanged?.()
      }
      await onRefresh()
      onNotify('系統與券商設定已儲存並套用')
      onClose()
    } catch (e) {
      onNotify(`儲存失敗：${(e as Error).message}`)
    } finally {
      setSaving(false)
    }
  }

  const handleTestTelegram = async () => {
    setTestingTg(true)
    try {
      const tgPatch: SettingsPatchPayload = {}
      if (tgToken.trim()) tgPatch.telegram_bot_token = tgToken.trim()
      if (tgChat !== initialSettingsRef.current.telegram_chat_id) tgPatch.telegram_chat_id = tgChat
      if (Object.keys(tgPatch).length > 0) {
        await api.updateSettings(tgPatch, acctId)
      }
      const res = await api.testTelegram(acctId)
      onNotify(res.message)
    } catch (e) {
      onNotify(`Telegram 測試失敗：${(e as Error).message}`)
    } finally {
      setTestingTg(false)
    }
  }

  return (
    <div
      className="fixed inset-0 z-50 flex items-end justify-center bg-black/75 backdrop-blur-sm sm:items-center sm:p-4"
      onClick={onClose}
    >
      <div
        className="max-h-[92vh] w-full max-w-2xl overflow-y-auto rounded-t-3xl border border-slate-800 bg-[#111622] shadow-2xl sm:rounded-2xl"
        onClick={(e) => e.stopPropagation()}
      >
        <div className="sticky top-0 z-10 flex items-center justify-between border-b border-slate-800 bg-[#111622]/95 px-5 py-4 backdrop-blur">
          <div>
            <h2 className="text-base font-bold text-white">
              設定中心 · 【{acctDisplayLabel}】
            </h2>
            <p className="text-[11px] text-slate-400">
              帳號專屬參數與憑證彼此隔離；若要切換其他帳號請點擊頂部帳號切換器
            </p>
          </div>
          <button
            type="button"
            onClick={onClose}
            className="rounded-xl p-1.5 text-slate-400 hover:bg-slate-800 hover:text-white"
          >
            <X className="h-5 w-5" />
          </button>
        </div>

        <div className="space-y-5 p-5">
          {/* 1. Current Isolated Account Header Card */}
          <section className="space-y-3 rounded-2xl border border-amber-500/30 bg-[#0E131D] p-4">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <h3 className="flex items-center gap-1.5 text-xs font-semibold text-amber-300">
                <Wifi className="h-4 w-4" /> 目前帳號資訊
                <span className="rounded bg-amber-500/15 px-1.5 py-0.5 text-[10px] text-amber-300">
                  目前帳號專屬
                </span>
              </h3>
              <span
                className={`rounded-full px-2 py-0.5 text-[11px] font-medium ${
                  broker.connected && broker.degraded
                    ? 'bg-amber-500/15 text-amber-300'
                    : broker.connected
                    ? 'bg-emerald-500/15 text-emerald-300'
                    : 'bg-rose-500/15 text-rose-300'
                }`}
              >
                {broker.connected && broker.degraded
                  ? `⚠️ 連線降級（自動重對帳中）· ${broker.account_id}`
                  : broker.connected
                  ? `已連線 · ${broker.account_id}`
                  : '未連線'}
              </span>
            </div>

            <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
              <label className="text-xs">
                <span className="text-slate-400">帳號自訂顯示名稱（選填，同步顯示於 Telegram 通知前綴）</span>
                <input
                  type="text"
                  maxLength={40}
                  value={accountLabel}
                  onChange={(e) => setAccountLabel(e.target.value)}
                  placeholder={`預設：${acctDefaultLabel}`}
                  className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 text-xs text-white"
                />
              </label>
              <div className="flex flex-col justify-between rounded-lg border border-slate-800 bg-[#0B0E14] px-3 py-2 text-[11px] text-slate-400">
                <div className="flex items-center gap-1.5 font-mono-num text-slate-300">
                  <DbIcon className="h-3.5 w-3.5 text-sky-400" />
                  獨立帳本：{account?.db_file || `grid_trader_${acctId}.db`}
                </div>
                <div className="mt-1 truncate text-[10px] text-slate-400">
                  狀態：{broker.message}
                </div>
                {broker.ca_expiry_warning && (
                  <div className="mt-1 text-[10px] font-semibold text-[#F23645]">
                    {broker.ca_expired
                      ? `⚠️ CA 憑證已過期（${broker.ca_expire_at ?? '未知'}），無法下單，請立即更新`
                      : `⚠️ CA 憑證將於 ${broker.ca_expire_at ?? ''} 到期（剩 ${broker.ca_days_left ?? '?'} 天），請盡速更新`}
                  </div>
                )}
              </div>
            </div>

            <div className="flex flex-wrap items-center justify-between gap-2 pt-1">
              <span className="text-[11px] text-slate-400">
                此處修改的費率、風控、急停與券商憑證皆僅套用於【{acctDisplayLabel}】，不會影響其他帳號。
              </span>
              <div className="flex items-center gap-2">
                {!isPaper && (
                  <button
                    type="button"
                    disabled={reconnecting}
                    onClick={handleReconnect}
                    className="inline-flex items-center gap-1 rounded-lg border border-sky-500/40 bg-sky-500/15 px-2.5 py-1 text-[11px] font-semibold text-sky-300 hover:bg-sky-500/25 disabled:opacity-50"
                  >
                    <RefreshCw className={`h-3 w-3 ${reconnecting ? 'animate-spin' : ''}`} />
                    {reconnecting ? '重連中...' : '重新連線券商'}
                  </button>
                )}
                {isPaper && (
                  <button
                    type="button"
                    disabled={resettingPaper}
                    onClick={handleResetPaper}
                    className="rounded-lg border border-rose-500/40 bg-rose-500/15 px-2.5 py-1 text-[11px] font-semibold text-rose-300 hover:bg-rose-500/25 disabled:opacity-50"
                  >
                    {resettingPaper ? '清空中...' : '清空紙上模擬帳本'}
                  </button>
                )}
              </div>
            </div>
          </section>

          {/* 2. Per-Account Credentials & Trading Rules */}
          <section className="space-y-3 rounded-2xl border border-slate-800 bg-[#0E131D] p-4">
            <h3 className="flex flex-wrap items-center gap-1.5 text-xs font-semibold text-slate-200">
              <KeyRound className="h-4 w-4 text-sky-400" />
              {isShioajiAccount
                ? `永豐 Shioaji v1.8+ 獨立憑證（僅用於【${acctDisplayLabel}】）`
                : '本帳號費率與交易風控規則'}
              <span className="rounded bg-amber-500/15 px-1.5 py-0.5 text-[10px] text-amber-300">
                目前帳號專屬
              </span>
            </h3>
            {isShioajiAccount ? (
              <>
                <div className="flex flex-wrap items-center justify-between gap-2">
                  <p className="text-[11px] text-slate-400">
                    此區憑證加密儲存於【{acctDisplayLabel}】專屬命名空間，模擬與實盤憑證完全隔離、絕不混用。
                  </p>
                  <div className="flex flex-wrap items-center gap-2">
                    {copyPeer && (!accounts.length || sameTierHasCreds) && (
                      <button
                        type="button"
                        disabled={copyingCreds}
                        onClick={() => handleCopyCreds(copyPeer.peer, copyPeer.label, false)}
                        className="inline-flex items-center gap-1 rounded-lg border border-emerald-500/40 bg-emerald-500/15 px-2.5 py-1 text-[11px] font-semibold text-emerald-300 hover:bg-emerald-500/25 disabled:opacity-50"
                      >
                        <Copy className="h-3 w-3" />
                        {copyingCreds ? '帶入並連線中...' : `從【${copyPeer.label}】帶入同環境金鑰與 CA`}
                      </button>
                    )}
                    {crossTierSource && (
                      <button
                        type="button"
                        disabled={copyingCreds}
                        onClick={() =>
                          handleCopyCreds(crossTierSource.account_id, crossTierSource.label, true)
                        }
                        className="inline-flex items-center gap-1 rounded-lg border border-amber-500/50 bg-amber-500/15 px-2.5 py-1 text-[11px] font-semibold text-amber-200 hover:bg-amber-500/25 disabled:opacity-50"
                      >
                        <Copy className="h-3 w-3" />
                        {copyingCreds
                          ? '帶入並連線中...'
                          : `從【${crossTierSource.label}】帶入永豐金鑰與 CA 並連線`}
                      </button>
                    )}
                    {(hasApiKey || hasSecretKey || hasCaPath || hasCaPass || hasPersonId) && (
                      <label className="flex cursor-pointer items-center gap-1.5 text-[11px] text-rose-300">
                        <input
                          type="checkbox"
                          checked={clearBrokerCreds}
                          onChange={(e) => setClearBrokerCreds(e.target.checked)}
                        />
                        清除此帳號現有憑證
                      </label>
                    )}
                  </div>
                </div>
                {/* Shioaji Streaming Subscription & API Traffic Quota Monitor */}
                <div className="grid grid-cols-3 gap-2 rounded-xl border border-sky-500/25 bg-[#0B121D] p-2.5 font-mono-num text-[11px]">
                  <div>
                    <div className="flex items-center gap-1 text-[10px] text-sky-300">
                      <Radio className="h-3 w-3" /> 即時推播訂閱
                    </div>
                    <div className="mt-0.5 font-bold text-white">
                      {broker.subscribed_count ?? 0} / {broker.subscription_limit ?? 150} 檔
                    </div>
                    <div className="text-[9px] text-slate-400">推播報價 0 流量額度</div>
                  </div>
                  <div>
                    <div className="text-[10px] text-slate-400">今日主動請求流量</div>
                    <div className="mt-0.5 font-bold text-white">
                      {fmtBytes(broker.usage_bytes)} / {fmtBytes(broker.usage_limit_bytes)}
                    </div>
                    <div className="text-[9px] text-emerald-300">
                      剩餘 {fmtBytes(broker.usage_remaining_bytes)}
                    </div>
                  </div>
                  <div>
                    <div className="text-[10px] text-slate-400">API 連線數</div>
                    <div className="mt-0.5 font-bold text-white">
                      {broker.usage_connections ?? (broker.connected ? 1 : 0)}
                    </div>
                    <div className="text-[9px] text-slate-400">事件回呼節流模式</div>
                  </div>
                  {broker.snapshot_requests != null && (
                    <div className="col-span-3 border-t border-sky-500/15 pt-1.5 text-[10px] text-slate-400">
                      推播優先省流量：主動快照{' '}
                      <b className="text-white">{broker.snapshot_requests}</b> 次（{broker.snapshot_symbols_requested ?? 0} 檔次）·
                      瀏覽改走免費行情 <b className="text-emerald-300">{broker.free_quote_requests ?? 0}</b> 次 · 推播快取命中{' '}
                      {broker.browse_cache_hits ?? 0} 次
                      {broker.quote_quiet_mode ? ' · 休市中：收盤價保留至下次開盤' : ''}
                    </div>
                  )}
                </div>
                <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
                  <label className="text-xs">
                    <span className="text-slate-400">API Key</span>
                    <input
                      type="text"
                      value={apiKey}
                      onChange={(e) => setApiKey(e.target.value)}
                      placeholder={hasApiKey ? '已設定（留空維持不變）' : '永豐 API 管理專區取得'}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
                    />
                  </label>
                  <label className="text-xs">
                    <span className="text-slate-400">Secret Key</span>
                    <input
                      type="password"
                      value={secretKey}
                      onChange={(e) => setSecretKey(e.target.value)}
                      placeholder={hasSecretKey ? '已設定（留空維持不變）' : '輸入 Secret Key'}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
                    />
                  </label>
                  <label className="text-xs sm:col-span-2">
                    <span className="text-slate-400">CA 憑證檔案路徑 (.pfx)</span>
                    <input
                      type="text"
                      value={caPath}
                      onChange={(e) => setCaPath(e.target.value)}
                      placeholder={
                        hasCaPath
                          ? '已設定（留空維持不變）'
                          : '例如 /path/to/grid-trader/certs/Sinopac.pfx'
                      }
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
                    />
                  </label>
                  <label className="text-xs">
                    <span className="text-slate-400">CA 憑證密碼</span>
                    <input
                      type="password"
                      value={caPass}
                      onChange={(e) => setCaPass(e.target.value)}
                      placeholder={hasCaPass ? '已設定（留空維持不變）' : '輸入 CA 密碼'}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
                    />
                  </label>
                  <label className="text-xs">
                    <span className="text-slate-400">身分證字號 (Person ID)</span>
                    <input
                      type="text"
                      value={personId}
                      onChange={(e) => setPersonId(e.target.value.toUpperCase())}
                      placeholder={hasPersonId ? '已設定（留空維持不變）' : '例如 A123456789'}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
                    />
                  </label>
                </div>
              </>
            ) : (
              <div className="rounded-xl border border-slate-800 bg-[#0B0E14] px-3 py-2.5 text-[11px] text-slate-400">
                {isPaper
                  ? '紙上模擬帳號免設定券商憑證。若要設定永豐美股／台股模擬或實盤的 API Key 與 CA 憑證，請先由頂部切換至對應帳號後再設定，避免跨帳號混填。'
                  : 'IBKR 盈透帳號預留給第二階段串接（目前僅提供獨立帳本與風控參數預先配置）。'}
              </div>
            )}
            {isTw ? (
              <div className="grid grid-cols-2 gap-3 pt-1 sm:grid-cols-5">
                <label className="text-xs">
                  <span className="text-slate-400">台股手續費折數 (0.2=2折)</span>
                  <input
                    type="number"
                    min={0}
                    max={1}
                    step="0.05"
                    value={twFeeDiscount}
                    onChange={(e) => setTwFeeDiscount(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">零股低收 (NT$)</span>
                  <input
                    type="number"
                    min={0}
                    max={500}
                    step="1"
                    value={twOddMinFee}
                    onChange={(e) => setTwOddMinFee(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">整張低收 (NT$)</span>
                  <input
                    type="number"
                    min={0}
                    max={500}
                    step="1"
                    value={twCommonMinFee}
                    onChange={(e) => setTwCommonMinFee(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">個股證交稅 (%)</span>
                  <input
                    type="number"
                    min={0}
                    max={5}
                    step="0.05"
                    value={twStockTaxPct}
                    onChange={(e) => setTwStockTaxPct(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">ETF 證交稅 (%)</span>
                  <input
                    type="number"
                    min={0}
                    max={5}
                    step="0.05"
                    value={twEtfTaxPct}
                    onChange={(e) => setTwEtfTaxPct(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
              </div>
            ) : (
              <div className="grid grid-cols-2 gap-3 pt-1 sm:grid-cols-4">
                <label className="text-xs">
                  <span className="text-slate-400">優惠費率 (%)</span>
                  <input
                    type="number"
                    step="0.01"
                    value={feeRate}
                    onChange={(e) => setFeeRate(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">月優惠上限 (USD)</span>
                  <input
                    type="number"
                    step="1000"
                    value={monthlyCap}
                    onChange={(e) => setMonthlyCap(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">超額牌告 (%)</span>
                  <input
                    type="number"
                    step="0.05"
                    value={overflowFeeRate}
                    onChange={(e) => setOverflowFeeRate(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">超額低收 (USD)</span>
                  <input
                    type="number"
                    step="1"
                    value={overflowMinFee}
                    onChange={(e) => setOverflowMinFee(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
              </div>
            )}

            {/* Off-Hours -> RTH Compensation Settings */}
            <div className="mt-2 space-y-2.5 border-t border-slate-800 pt-3">
              <div className="text-xs font-semibold text-amber-300">
                {isTw
                  ? `台股盤外意圖 · 08:30 起直接掛${isPaper ? '模擬' : '真實'} ROD 限價單（無緩衝、跳空不撤單）`
                  : acctId.startsWith('shioaji')
                  ? '永豐非 23 小時交易 · 開盤補償規則（台北 冬令 22:30／夏令 21:30）'
                  : '美股盤外觸價 · 開盤補償規則（台北 冬令 22:30／夏令 21:30）'}
              </div>
              <div className={`grid grid-cols-1 gap-3 ${isTw ? 'sm:grid-cols-2' : 'sm:grid-cols-3'}`}>
                {!isTw && (
                <label className="text-xs">
                  <span className="text-slate-400">開盤防插針緩衝（分鐘）</span>
                  <input
                    type="number"
                    min={0}
                    max={30}
                    value={openBufferMin}
                    onChange={(e) => setOpenBufferMin(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                )}
                <label className="text-xs">
                  <span className="text-slate-400">買進價格上限 (+%，跳空時掛在上限等回落，不撤單)</span>
                  <input
                    type="number"
                    min={0.5}
                    max={15}
                    step="0.5"
                    value={maxGapChasePct}
                    onChange={(e) => setMaxGapChasePct(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
                <label className="text-xs">
                  <span className="text-slate-400">賣出價格底線 (-%，跳空時掛在底價等反彈，不撤單)</span>
                  <input
                    type="number"
                    min={0.5}
                    max={15}
                    step="0.5"
                    value={maxSellGapDropPct}
                    onChange={(e) => setMaxSellGapDropPct(Number(e.target.value))}
                    className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                  />
                </label>
              </div>
              <label className="flex cursor-pointer items-center gap-2 text-xs text-slate-300">
                <input
                  type="checkbox"
                  checked={protectSellAvgCost}
                  onChange={(e) => setProtectSellAvgCost(e.target.checked)}
                  className="h-4 w-4 accent-[#F96A24]"
                />
                <span>機器人停利均價保底（停利單永遠以「目標價／含費均價」為底線掛{isPaper ? '模擬' : '真實'}限價單，跌破時續掛等反彈，絕不撤單）</span>
              </label>
              {isPaper && (
              <label className="flex cursor-pointer items-center gap-2 text-xs text-slate-300">
                <input
                  type="checkbox"
                  checked={enforceRthPaper}
                  onChange={(e) => setEnforceRthPaper(e.target.checked)}
                  className="h-4 w-4 accent-[#F96A24]"
                />
                <span>
                  {isTw
                    ? '紙上模擬亦依台股交易時段排隊（盤外意圖 08:30 起才模擬掛 ROD）'
                    : '紙上模擬亦強制啟用非正規盤自動排隊（盤外觸價排至美股開盤補償）'}
                </span>
              </label>
              )}

              {/* Smart Proximity Staging (Anti-Capital-Lock) */}
              <div className="mt-2 space-y-2 border-t border-slate-800 pt-3">
                <div className="text-xs font-semibold text-emerald-300">
                  {isTw
                    ? `價格逼近才掛單規則不適用台股（所有有效目標價 08:30 起直接掛${isPaper ? '模擬' : '真實'} ROD）`
                    : '防卡圈存資金 · 價格逼近才掛單規則（遠離目標一律由軟體盯盤、0 元佔用）'}
                </div>
                <div className={`grid grid-cols-1 gap-3 ${isTw ? '' : 'sm:grid-cols-3'}`}>
                  {!isTw && (
                  <>
                  <label className="text-xs">
                    <span className="text-slate-400">高機率預掛門檻 (%)</span>
                    <input
                      type="number"
                      min={0}
                      max={5}
                      step="0.1"
                      value={proximityStagePct}
                      onChange={(e) => setProximityStagePct(Number(e.target.value))}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                    />
                  </label>
                  <label className="text-xs">
                    <span className="text-slate-400">拉遠自動撤單釋放 (%)</span>
                    <input
                      type="number"
                      min={0.5}
                      max={10}
                      step="0.5"
                      value={proximityWithdrawPct}
                      onChange={(e) => setProximityWithdrawPct(Number(e.target.value))}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                    />
                  </label>
                  </>
                  )}
                  <label className="text-xs">
                    <span className="text-slate-400">介面「逼近中」提示 (%)</span>
                    <input
                      type="number"
                      min={0.5}
                      max={10}
                      step="0.5"
                      value={approachAlertPct}
                      onChange={(e) => setApproachAlertPct(Number(e.target.value))}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                    />
                  </label>
                </div>
                <p className="text-[11px] text-slate-400">
                  {isTw
                    ? '台股不適用逼近掛單：今日漲跌停範圍內所有有效買點與 TP1／TP2 於 08:30 起直接掛 ROD 限價單（整股＋零股），收盤未成交次一交易日重掛。'
                    : `預設距目標 ≤ ${proximityStagePct}% 才真正送出限價單（設為 0 則完全觸價才送單）；若價格反向拉遠逾 ${proximityWithdrawPct}% 立即自動撤單釋放${acctId.startsWith('shioaji') ? '永豐複委託圈存額度' : '買進額度'}。`}
                </p>
              </div>

              {/* Periodic Broker Order / Position / Account Cash Reconciliation */}
              <div className="mt-2 space-y-2.5 border-t border-slate-800 pt-3">
                <div className="text-xs font-semibold text-purple-300">
                  券商 API 定期對帳（掛單成交回報、庫存股數與交割戶{isTw ? '台幣' : '美元'}資金）{isPaper ? '（紙上模擬不適用）' : ''}
                </div>
                <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
                  <label className="text-xs">
                    <span className="text-slate-400">定期對帳週期（分鐘）</span>
                    <input
                      type="number"
                      min={1}
                      max={60}
                      step="1"
                      value={reconcileIntervalMin}
                      onChange={(e) => setReconcileIntervalMin(Number(e.target.value))}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                    />
                  </label>
                  <label className="text-xs">
                    <span className="text-slate-400">資金差額警示門檻 ({ccy})</span>
                    <input
                      type="number"
                      min={0.1}
                      max={100000}
                      step={isTw ? '10' : '0.5'}
                      value={cashToleranceUsd}
                      onChange={(e) => setCashToleranceUsd(Number(e.target.value))}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                    />
                  </label>
                </div>
                <label className="flex cursor-pointer items-center gap-2 text-xs text-slate-300">
                  <input
                    type="checkbox"
                    checked={autoSyncCash}
                    onChange={(e) => setAutoSyncCash(e.target.checked)}
                    className="h-4 w-4 accent-[#F96A24]"
                  />
                  <span>無未結委託時，自動將交割戶可用{isTw ? '台幣' : '美元'}對齊券商 API（不影響玉山備用金與抽水池；關閉時僅警示由你一鍵確認）</span>
                </label>
              </div>

              {/* Anti-Default Buy Hard Gate */}
              <div className="mt-2 space-y-2.5 border-t border-slate-800 pt-3">
                <div className="flex flex-wrap items-center justify-between gap-2">
                  <div className="text-xs font-semibold text-emerald-300">
                    🛡️ 防違約交割 · 買進資金硬閘門（底層強制驗證，絕不阻擋賣出與停利）
                  </div>
                  {antiDefaultGuard?.cash_block_active && (
                    <span className="rounded bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                      防違約攔截中（將自動恢復）
                    </span>
                  )}
                </div>
                <label className="flex cursor-pointer items-center gap-2 text-xs text-slate-300">
                  <input
                    type="checkbox"
                    checked={strictLiveBalanceCheck}
                    onChange={(e) => setStrictLiveBalanceCheck(e.target.checked)}
                    className="h-4 w-4 accent-[#F96A24]"
                  />
                  <span>
                    {isTw
                      ? '實盤下單前強制向券商 API 驗證交割戶即時台幣餘額（查無餘額時 Fail-Closed 拒買；API 恢復後自動解鎖）'
                      : '實盤下單前強制向券商 API 驗證即時美元餘額（查無美元餘額或僅回傳台幣時 Fail-Closed 拒買；API 恢復後自動解鎖）'}
                  </span>
                </label>
                <label className="flex cursor-pointer items-center gap-2 text-xs text-slate-300">
                  <input
                    type="checkbox"
                    checked={blockBuyOnCashMismatch}
                    onChange={(e) => setBlockBuyOnCashMismatch(e.target.checked)}
                    className="h-4 w-4 accent-[#F96A24]"
                  />
                  <span>
                    券商實盤{isTw ? '台幣' : '美元'}低於本機帳本（例如券商端匯出資金）時自動暫停新買單，待補足資金或對帳一致後自動恢復
                  </span>
                </label>
                <label className="flex cursor-pointer items-center gap-2 text-xs text-slate-300">
                  <input
                    type="checkbox"
                    checked={protectActiveBotReserve}
                    onChange={(e) => setProtectActiveBotReserve(e.target.checked)}
                    className="h-4 w-4 accent-[#F96A24]"
                  />
                  <span>
                    手動現股與自組 ETF 買進時，預扣所有運行中機器人待買網格預備金（防止誤下單吃掉網格加碼資金；不影響機器人彼此運作與賣出）
                  </span>
                </label>
                <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
                  <label className="text-xs">
                    <span className="text-slate-400">買進安全預留緩衝（% ，0–20%）</span>
                    <input
                      type="number"
                      min={0}
                      max={20}
                      step="0.5"
                      value={buyCashBufferPct}
                      onChange={(e) => setBuyCashBufferPct(Number(e.target.value))}
                      className="mt-1 w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-1.5 font-mono-num text-xs text-white"
                    />
                  </label>
                  <div className="flex flex-col justify-center rounded-lg border border-slate-800 bg-[#0B0E14] px-3 py-2 text-[11px] text-slate-400">
                    <div>
                      有效買進可用{isTw ? '台幣' : '美元'}：
                      <span className="ml-1 font-mono-num font-semibold text-emerald-300">
                        {fmtMoney(
                          antiDefaultGuard?.effective_free_cash_usd ??
                            antiDefaultGuard?.local_free_cash_usd ??
                            0,
                          ccy
                        )}
                      </span>
                    </div>
                    <div className="mt-0.5 text-[10px] text-slate-500">
                      採本機自由現金與券商即時可用之保守最小值，且絕不預支未交割賣款（{isTw ? 'T+2' : 'T+1'}）
                    </div>
                  </div>
                </div>
              </div>
            </div>
          </section>

          {/* 3. Market Color Scheme Toggle (Global) */}
          <div className="flex items-center gap-2 pt-1 text-[11px] font-semibold text-sky-300">
            <Globe className="h-3.5 w-3.5" />
            <span>跨帳號全域共用設定（套用於所有 7 個帳號）</span>
          </div>
          <section className="space-y-2.5">
            <h3 className="flex items-center gap-1.5 text-xs font-semibold text-slate-200">
              <Palette className="h-4 w-4 text-emerald-400" /> 漲跌顏色風格（即時切換 K 線與損益）
            </h3>
            <div className="grid grid-cols-2 gap-2.5">
              <button
                type="button"
                onClick={() => setColorScheme('us')}
                className={`rounded-xl border p-3 text-left text-xs transition ${
                  colorScheme === 'us'
                    ? 'border-emerald-500 bg-emerald-500/12 text-white'
                    : 'border-slate-800 bg-[#0E131D] text-slate-400'
                }`}
              >
                <div className="font-bold">美股 / Pionex 配色（預設）</div>
                <div className="mt-0.5 text-[11px]">
                  <span className="text-emerald-400">綠漲</span> ·{' '}
                  <span className="text-rose-400">紅跌</span>
                </div>
              </button>
              <button
                type="button"
                onClick={() => setColorScheme('tw')}
                className={`rounded-xl border p-3 text-left text-xs transition ${
                  colorScheme === 'tw'
                    ? 'border-rose-500 bg-rose-500/12 text-white'
                    : 'border-slate-800 bg-[#0E131D] text-slate-400'
                }`}
              >
                <div className="font-bold">台股習慣配色</div>
                <div className="mt-0.5 text-[11px]">
                  <span className="text-rose-400">紅漲</span> ·{' '}
                  <span className="text-emerald-400">綠跌</span>
                </div>
              </button>
            </div>
          </section>

          {/* 4. Optional Telegram Push */}
          <section className="space-y-2.5 rounded-2xl border border-slate-800 bg-[#0E131D] p-4">
            <div className="flex items-center justify-between">
              <h3 className="flex items-center gap-1.5 text-xs font-semibold text-slate-200">
                <Send className="h-4 w-4 text-sky-400" /> Telegram 手機推播（掛單／成交／風控即時通知）
              </h3>
              <button
                type="button"
                disabled={testingTg}
                onClick={handleTestTelegram}
                className="inline-flex items-center gap-1 rounded-lg border border-sky-500/40 bg-sky-500/15 px-2.5 py-1 text-[11px] font-semibold text-sky-300 hover:bg-sky-500/25"
              >
                <RefreshCw className={`h-3 w-3 ${testingTg ? 'animate-spin' : ''}`} /> 發送測試訊息
              </button>
            </div>
            <div className="grid grid-cols-1 gap-2.5 sm:grid-cols-2">
              <input
                type="password"
                value={tgToken}
                onChange={(e) => setTgToken(e.target.value)}
                placeholder={hasTgToken ? '已設定（留空維持不變）' : 'Bot Token (由 @BotFather 取得)'}
                className="rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
              />
              <input
                type="text"
                value={tgChat}
                onChange={(e) => setTgChat(e.target.value)}
                placeholder="Chat ID (你的 Telegram 數字 ID)"
                className="rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
              />
            </div>
          </section>

          {/* 5. Access PIN & Standalone Android App / Cloudflare Tunnel Guide */}
          <section className="space-y-3 rounded-2xl border border-slate-800 bg-[#0E131D] p-4">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <h3 className="flex items-center gap-1.5 text-xs font-semibold text-slate-200">
                <Smartphone className="h-4 w-4 text-amber-400" /> 獨立 Android App · 免 Tailscale 遠端連線
              </h3>
              {onOpenServerConnect && (
                <button
                  type="button"
                  onClick={() => {
                    onClose()
                    onOpenServerConnect()
                  }}
                  className="rounded-lg border border-[#F96A24]/45 bg-[#F96A24]/15 px-2.5 py-1 text-[11px] font-semibold text-[#F96A24] hover:bg-[#F96A24]/25"
                >
                  切換後端伺服器
                </button>
              )}
            </div>

            <div className="rounded-lg border border-slate-800 bg-[#0B0E14] px-3 py-2 font-mono-num text-[11px] text-slate-300">
              目前連線主機：
              <span className="text-sky-300">
                {getServerUrl() || (isNativeApp() ? '尚未設定' : window.location.origin)}
              </span>
            </div>

            <ol className="list-decimal space-y-1 pl-4 text-xs text-slate-400">
              <li>
                後端可部署於自建 Linux VPS，24 小時穩定盯盤並原生支援 Linux 永豐 Shioaji 複委託與台股。
              </li>
              <li>
                外部連線採 <strong className="text-emerald-300">私有 CA 雙向憑證（mTLS）＋ PIN 碼鎖</strong>雙重防護：未持有憑證的陌生連線於 TLS 握手階段即被直接攔截。
              </li>
              <li>
                Android App 已直接內嵌 CA 與客戶端憑證，安裝後免裝 Tailscale、免手動設網址，打開輸入 PIN 碼即可全螢幕控管。
              </li>
            </ol>

            <div className="border-t border-slate-800 pt-3">
              <div className="mb-1.5 flex items-center justify-between text-xs">
                <span className="flex items-center gap-1.5 text-slate-300">
                  <Lock className="h-3.5 w-3.5 text-amber-400" /> 網頁／App 存取 PIN 碼鎖（開放公網必設）
                </span>
                {settings.has_pin && (
                  <label className="flex items-center gap-1 text-[11px] text-rose-300">
                    <input
                      type="checkbox"
                      checked={clearPin}
                      onChange={(e) => setClearPin(e.target.checked)}
                    />
                    清除現有 PIN
                  </label>
                )}
              </div>
              <input
                type="password"
                value={pin}
                disabled={clearPin}
                onChange={(e) => setPin(e.target.value)}
                placeholder={settings.has_pin ? '已設定 PIN（輸入 8 碼以上新碼覆蓋）' : '輸入 8 碼以上強 PIN 啟用防護'}
                className="w-full rounded-lg border border-slate-700 bg-[#0B0E14] px-3 py-2 font-mono-num text-xs text-white"
              />
            </div>
          </section>

          <div className="flex justify-end gap-2.5 pt-2">
            <button
              type="button"
              onClick={onClose}
              className="rounded-xl border border-slate-700 px-4 py-2.5 text-xs font-medium text-slate-300 hover:bg-slate-800"
            >
              取消
            </button>
            <button
              type="button"
              disabled={saving}
              onClick={handleSave}
              className="inline-flex items-center gap-1.5 rounded-xl bg-amber-500 px-5 py-2.5 text-xs font-bold text-slate-950 hover:bg-amber-400 disabled:opacity-50"
            >
              {saving ? (
                '套用中...'
              ) : (
                <>
                  <Save className="h-4 w-4" /> 儲存並套用設定
                </>
              )}
            </button>
          </div>
        </div>
      </div>
    </div>
  )
}
