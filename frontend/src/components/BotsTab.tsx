import { useState } from 'react'
import { corporateActionBadge } from '../utils/botControls'
import { tickerExamples, waitingBuyLabel } from '../utils/marketCopy'
import {
  Activity,
  ArrowDownToLine,
  Bot,
  ChevronRight,
  Pause,
  Play,
  Plus,
} from 'lucide-react'
import type { BotItem, BrokerType, ColorScheme, CurrencyType } from '../types'
import {
  fmtBotPrice,
  fmtMoney,
  fmtPrice,
  fmtSignedMoney,
  fmtSignedPct,
  getMarketColors,
} from '../utils/format'
import { EtfBadge } from './EtfBasketLegs'
import { ExtractGridProfitModal } from './ExtractGridProfitModal'
import { PriceLadder } from './PriceLadder'

interface BotsTabProps {
  bots: BotItem[]
  accountId?: BrokerType
  currency?: CurrencyType
  colorScheme: ColorScheme
  onSelectBot: (bot: BotItem) => void
  /** Tapping a Custom ETF bot's header also opens that ETF in the trading terminal */
  onOpenEtf?: (bot: BotItem) => void
  onTogglePause: (botId: string) => Promise<void>
  onRefresh?: () => Promise<void>
  onNotify?: (msg: string) => void
  onGoCreate: () => void
}

const STATUS_BADGE: Record<string, { label: string; cls: string }> = {
  monitoring: {
    label: '盯盤待機',
    cls: 'border-sky-500/35 bg-sky-500/15 text-sky-300',
  },
  holding: {
    label: '持倉運作中',
    cls: 'border-emerald-500/35 bg-emerald-500/15 text-emerald-300',
  },
  trailing: {
    label: '移動停利追蹤',
    cls: 'border-purple-500/45 bg-purple-500/20 text-purple-300',
  },
  paused: {
    label: '已暫停',
    cls: 'border-slate-600/50 bg-slate-800 text-slate-400',
  },
}

export function BotsTab({
  bots,
  accountId = 'paper',
  currency = 'USD',
  colorScheme,
  onSelectBot,
  onOpenEtf,
  onTogglePause,
  onRefresh,
  onNotify,
  onGoCreate,
}: BotsTabProps) {
  const [filter, setFilter] = useState<'all' | 'classic_grid' | 'wide_grid' | 'core_dca' | 'active'>('all')
  const [busyId, setBusyId] = useState<string | null>(null)
  const [extractBot, setExtractBot] = useState<BotItem | null>(null)
  const colors = getMarketColors(colorScheme)

  const filtered = bots.filter((b) => {
    if (filter === 'classic_grid') return b.strategy_type === 'classic_grid'
    if (filter === 'wide_grid') return b.strategy_type === 'wide_grid'
    if (filter === 'core_dca') return b.strategy_type === 'core_dca'
    if (filter === 'active') return b.status !== 'paused'
    return true
  })

  const runAction = async (id: string, fn: () => Promise<void>) => {
    setBusyId(id)
    try {
      await fn()
    } finally {
      setBusyId(null)
    }
  }

  return (
    <div className="space-y-4">
      {/* Header & Filter Pills */}
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-wrap items-center gap-1.5">
          {(
            [
              ['all', `全部 (${bots.length})`],
              ['classic_grid', '普通網格'],
              ['wide_grid', '寬網格抽水'],
              ['core_dca', '核心個股分批'],
              ['active', '運行中'],
            ] as const
          ).map(([key, label]) => (
            <button
              key={key}
              type="button"
              onClick={() => setFilter(key)}
              className={`rounded-xl px-3 py-1.5 text-xs font-medium transition ${
                filter === key
                  ? 'bg-amber-500 text-slate-950 font-semibold'
                  : 'border border-slate-800 bg-[#131822] text-slate-300 hover:border-slate-700'
              }`}
            >
              {label}
            </button>
          ))}
        </div>

        <button
          type="button"
          onClick={onGoCreate}
          className="inline-flex items-center gap-1.5 rounded-xl bg-amber-500 px-3.5 py-2 text-xs font-bold text-slate-950 shadow-md shadow-amber-500/20 transition hover:bg-amber-400"
        >
          <Plus className="h-4 w-4" /> 建立新機器人
        </button>
      </div>

      {/* Bot Cards Grid */}
      {filtered.length === 0 ? (
        <div className="flex flex-col items-center justify-center rounded-2xl border border-dashed border-slate-800 bg-[#131822]/60 py-14 text-center">
          <Bot className="h-10 w-10 text-slate-600" />
          <p className="mt-3 text-sm font-medium text-slate-300">目前尚無符合條件的交易機器人</p>
          <p className="mt-1 text-xs text-slate-500">
            點擊上方「建立新機器人」，10 秒完成 {tickerExamples(currency === 'TWD' ? 'TW' : 'US')} 倒金字塔寬網格設定
          </p>
          <button
            type="button"
            onClick={onGoCreate}
            className="mt-4 inline-flex items-center gap-1.5 rounded-xl bg-amber-500 px-4 py-2 text-xs font-bold text-slate-950 hover:bg-amber-400"
          >
            <Plus className="h-4 w-4" /> 立即建立機器人
          </button>
        </div>
      ) : (
        <div className="grid grid-cols-1 gap-4 xl:grid-cols-2">
          {filtered.map((bot) => {
            const baseSt = STATUS_BADGE[bot.status] || STATUS_BADGE.monitoring
            // TW buy points rest as real ROD orders: the bot is waiting for a fill, not watching
            const st = currency === 'TWD' && baseSt === STATUS_BADGE.monitoring ? { ...baseSt, label: waitingBuyLabel('TW') } : baseSt
            const isClassic = bot.strategy_type === 'classic_grid' && Boolean(bot.classic_grid)
            const filledCount = bot.tranches.filter((t) => t.status === 'filled').length
            const heldGridCount = isClassic
              ? (bot.classic_grid?.levels || []).filter((lv) => lv.holding_shares > 0).length
              : 0

            return (
              <div
                key={bot.id}
                className="flex flex-col justify-between rounded-2xl border border-slate-800/90 bg-[#131822] p-4 transition hover:border-amber-500/45"
              >
                {/* Card Header */}
                <div>
                  <div className="flex items-start justify-between gap-2">
                    <button
                      type="button"
                      onClick={() => {
                        if (bot.custom_etf_id) onOpenEtf?.(bot)
                        onSelectBot(bot)
                      }}
                      className="group min-w-0 text-left"
                    >
                      <div className="flex flex-wrap items-center gap-2">
                        <span className="font-mono-num text-lg font-bold text-white group-hover:text-amber-300">
                          {bot.symbol}
                        </span>
                        {bot.custom_etf_id && <EtfBadge />}
                        <span
                          className={`rounded-md px-1.5 py-0.5 text-[10px] font-semibold ${
                            isClassic
                              ? 'bg-emerald-500/20 text-emerald-300'
                              : bot.strategy_type === 'core_dca'
                              ? 'bg-sky-500/20 text-sky-300'
                              : 'bg-amber-500/15 text-amber-300'
                          }`}
                        >
                          {isClassic ? '普通網格' : bot.strategy_type === 'core_dca' ? '核心分批' : '寬網格'}
                        </span>
                        <span className={`rounded-full border px-2 py-0.5 text-[11px] font-medium ${st.cls}`}>
                          {st.label}
                        </span>
                        {isClassic && bot.classic_grid ? (
                          <span className="rounded-md bg-slate-800/90 px-1.5 py-0.5 text-[10px] text-slate-400">
                            套利 {bot.classic_grid.completed_arbitrage_count} 次
                          </span>
                        ) : (
                          <span className="rounded-md bg-slate-800/90 px-1.5 py-0.5 text-[10px] text-slate-400">
                            第 {bot.cycle_count} 輪
                          </span>
                        )}
                        {bot.pause_reason === 'classic_grid_edit_wait_cancel' && (
                          <span className="rounded-md bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-amber-300">
                            待撤單套用修改
                          </span>
                        )}
                        {isClassic && bot.classic_grid?.exit_active && (
                          <span className="rounded-md bg-rose-500/20 px-1.5 py-0.5 text-[10px] font-semibold text-rose-300">
                            清倉出場中
                          </span>
                        )}
                        {bot.buy_paused && (
                          <span className="rounded-md bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-medium text-amber-300">
                            停止加碼
                          </span>
                        )}
                        {(() => {
                          const ca = corporateActionBadge(bot)
                          return ca ? (
                            <span
                              title={bot.corporate_action_note || ca.label}
                              className={`rounded-md px-1.5 py-0.5 text-[10px] font-semibold ${
                                ca.tone === 'danger' ? 'bg-[#F23645]/20 text-[#FF8A93]' : 'bg-amber-500/20 text-amber-300'
                              }`}
                            >
                              {ca.label}
                            </span>
                          ) : null
                        })()}
                        {(bot.etf_gap_count ?? 0) > 0 && (
                          <span className="rounded-md bg-amber-500/20 px-1.5 py-0.5 text-[10px] font-medium text-amber-300">
                            缺口補單 {bot.etf_gap_count} 檔
                          </span>
                        )}
                        {bot.is_simulated_override && (
                          <span className="rounded-md bg-purple-500/20 px-1.5 py-0.5 text-[10px] font-medium text-purple-300">
                            模擬測試中
                          </span>
                        )}
                      </div>
                      <p className="mt-0.5 truncate text-xs text-slate-400">{bot.name}</p>
                    </button>

                    <div className={bot.custom_etf_id ? 'shrink-0 text-right' : 'text-right'}>
                      <div className="font-mono-num text-base font-bold text-white">
                        {bot.current_price != null ? fmtBotPrice(bot, bot.current_price, currency) : '—'}
                      </div>
                      <div
                        className={`font-mono-num text-xs ${
                          bot.change_pct != null ? colors.pnlText(bot.change_pct) : 'text-amber-300'
                        }`}
                      >
                        {bot.change_pct != null ? fmtSignedPct(bot.change_pct) : '無報價'}
                      </div>
                    </div>
                  </div>

                  {/* Pionex-style 4-metric strip */}
                  <div className="mt-3.5 grid grid-cols-2 gap-2.5 sm:grid-cols-4">
                    <div className="rounded-xl bg-[#0E131D] p-2.5">
                      <div className="text-[11px] text-slate-400">總額度 / 已進場</div>
                      <div className="mt-0.5 font-mono-num text-sm font-bold text-slate-100">
                        {fmtMoney(bot.budget_usd, currency, 0)}
                      </div>
                      <div className="text-[10px] text-slate-500">
                        {isClassic && bot.classic_grid
                          ? `持倉 ${heldGridCount}/${bot.classic_grid.grid_count} 格 · 每格 ${bot.classic_grid.per_grid_shares} 股 · ${bot.total_shares} 股`
                          : `已建倉 ${filledCount}/${bot.tranches.length} 批 · ${bot.total_shares} 股`}
                      </div>
                    </div>

                    <div className="rounded-xl bg-[#0E131D] p-2.5">
                      <div className="text-[11px] text-slate-400">持倉均價</div>
                      <div className="mt-0.5 font-mono-num text-sm font-bold text-sky-300">
                        {bot.avg_cost > 0 ? fmtBotPrice(bot, bot.avg_cost, currency) : '尚未持倉'}
                      </div>
                      <div className="text-[10px] text-slate-500">
                        市值 {fmtMoney(bot.market_value_usd, currency, 0)}
                      </div>
                    </div>

                    <div className="rounded-xl bg-[#0E131D] p-2.5">
                      <div className="text-[11px] text-slate-400">未實現浮盈</div>
                      <div
                        className={`mt-0.5 font-mono-num text-sm font-bold ${colors.pnlText(
                          bot.unrealized_pnl_usd
                        )}`}
                      >
                        {fmtSignedMoney(bot.unrealized_pnl_usd, currency)}
                      </div>
                      <div
                        className={`font-mono-num text-[10px] ${colors.pnlText(
                          bot.unrealized_pnl_pct
                        )}`}
                      >
                        {fmtSignedPct(bot.unrealized_pnl_pct)}
                      </div>
                    </div>

                    <div className="rounded-xl bg-[#0E131D] p-2.5">
                      <div className="text-[11px] text-amber-300/90">
                        {bot.strategy_type === 'classic_grid' ? '網格套利 / 可提' : '已抽水現金'}
                      </div>
                      <div className="mt-0.5 font-mono-num text-sm font-bold text-amber-300">
                        {bot.strategy_type === 'classic_grid' && bot.classic_grid
                          ? fmtMoney(bot.classic_grid.realized_grid_profit_usd, currency)
                          : fmtMoney(bot.skimmed_profit_usd, currency)}
                      </div>
                      <div className="text-[10px] text-slate-500">
                        {bot.strategy_type === 'classic_grid' && bot.classic_grid
                          ? `可提 ${fmtMoney(bot.classic_grid.withdrawable_grid_profit_usd ?? Math.max(0, bot.classic_grid.realized_grid_profit_usd - bot.classic_grid.extracted_profit_usd), currency)} · ${bot.classic_grid.completed_arbitrage_count} 次`
                          : `抽水比例 ${bot.skim_ratio_pct}%`}
                      </div>
                    </div>
                  </div>

                  {/* Classic Grid Summary OR Signature Pionex Wide-Grid Price Ladder */}
                  {bot.strategy_type === 'classic_grid' && bot.classic_grid ? (
                    <div className="mt-3 rounded-xl border border-slate-800/80 bg-[#0E131D] px-3 py-2 font-mono-num text-[11px] text-slate-300">
                      <div className="flex flex-wrap items-center justify-between gap-2">
                        <span>
                          區間 {fmtPrice(bot.classic_grid.lower_price, currency)} ~{' '}
                          {fmtPrice(bot.classic_grid.upper_price, currency)}
                        </span>
                        <span className="text-amber-300">
                          {bot.classic_grid.grid_count} 格 ·{' '}
                          {bot.classic_grid.grid_mode === 'geometric' ? '等比' : '等差'} · 已提取{' '}
                          {fmtMoney(bot.classic_grid.extracted_profit_usd, currency)}
                        </span>
                      </div>
                    </div>
                  ) : (
                    <PriceLadder bot={bot} currency={currency} />
                  )}
                </div>

                {/* Card Footer Actions */}
                <div className="mt-3.5 flex flex-wrap items-center justify-between gap-2 border-t border-slate-800/80 pt-3">
                  <div className="flex items-center gap-2">
                    <button
                      type="button"
                      disabled={busyId === bot.id}
                      onClick={() => runAction(bot.id, () => onTogglePause(bot.id))}
                      className="inline-flex items-center gap-1 rounded-lg border border-slate-700 bg-slate-800/70 px-2.5 py-1.5 text-[11px] font-medium text-slate-300 transition hover:bg-slate-700"
                    >
                      {bot.status === 'paused' ? (
                        <>
                          <Play className="h-3 w-3 text-emerald-400" /> 恢復
                        </>
                      ) : (
                        <>
                          <Pause className="h-3 w-3 text-amber-400" /> 暫停
                        </>
                      )}
                    </button>
                    {bot.strategy_type === 'classic_grid' && bot.classic_grid && (
                      <button
                        type="button"
                        onClick={() => setExtractBot(bot)}
                        className="inline-flex items-center gap-1 rounded-lg border border-emerald-500/40 bg-emerald-500/15 px-2.5 py-1.5 text-[11px] font-semibold text-emerald-300 transition hover:bg-emerald-500 hover:text-slate-950"
                      >
                        <ArrowDownToLine className="h-3 w-3" /> 提取套利資金
                      </button>
                    )}
                  </div>

                  <button
                    type="button"
                    onClick={() => onSelectBot(bot)}
                    className="inline-flex items-center gap-1 rounded-lg bg-slate-800 px-3 py-1.5 text-xs font-semibold text-white transition hover:bg-amber-500 hover:text-slate-950"
                  >
                    <Activity className="h-3.5 w-3.5" /> K 線與控制面板
                    <ChevronRight className="h-3.5 w-3.5" />
                  </button>
                </div>
              </div>
            )
          })}
        </div>
      )}

      {extractBot && (
        <ExtractGridProfitModal
          bot={extractBot}
          accountId={accountId}
          currency={currency}
          onClose={() => setExtractBot(null)}
          onExtracted={async (msg) => {
            if (onRefresh) await onRefresh()
            onNotify?.(msg)
          }}
        />
      )}
    </div>
  )
}
