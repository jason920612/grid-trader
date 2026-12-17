export type StrategyType = 'wide_grid' | 'core_dca' | 'classic_grid'
export type ClassicGridMode = 'arithmetic' | 'geometric'
export type ExecutionMode = 'full_auto'
export type AnchorMode = 'deep_dip' | 'swing_high'
export type BotStatus = 'monitoring' | 'holding' | 'trailing' | 'paused'
export type ColorScheme = 'us' | 'tw'
export type BrokerType =
  | 'paper'
  | 'shioaji_sim'
  | 'shioaji_live'
  | 'ibkr'
  | 'paper_tw'
  | 'shioaji_tw_sim'
  | 'shioaji_tw_live'
export type MarketType = 'US' | 'TW'
export type CurrencyType = 'USD' | 'TWD'
export type TifType = 'DAY' | 'ATC' | 'ROD' | 'IOC' | 'FOK'

/** One constituent of a Custom ETF bot batch / take-profit tier (empty list for ordinary bots). */
export interface ETFBasketLeg {
  symbol: string
  name_zh: string
  target_weight_pct: number
  est_price: number
  est_cost_usd: number
  planned_shares: number
  filled_shares: number
  filled_value_usd: number
  attempts: number
  last_error: string
  halt_reason: string
  user_hold_date: string | null
}

interface ETFBasketState {
  etf_legs?: ETFBasketLeg[]
  etf_basket_id?: string | null
  etf_fired_date?: string | null
  etf_fired_nav?: number | null
}

export interface TrancheState extends ETFBasketState {
  index: number
  weight_pct: number
  drop_pct: number
  trigger_price: number
  allocated_usd: number
  planned_shares: number
  filled_shares: number
  fill_price: number | null
  filled_at: string | null
  staged_order_id?: string | null
  staged_at?: string | null
  distance_pct?: number | null
  user_hold_date?: string | null
  /** Wave 2 (A1): 立即進場第 1 批 daily cap (reference x (1 + pct)) until filled */
  immediate_cap_pct?: number | null
  status:
    | 'waiting'
    | 'staged'
    | 'submitted'
    | 'cancel_pending'
    | 'unknown'
    | 'filled'
    | 'skipped'
}

export interface TakeProfitTierState extends ETFBasketState {
  tier: number
  label: string
  target_profit_pct: number | null
  trailing_drop_pct: number | null
  sell_ratio_pct: number
  planned_shares: number
  target_price: number | null
  filled_shares: number
  fill_price: number | null
  filled_at: string | null
  staged_order_id?: string | null
  staged_at?: string | null
  distance_pct?: number | null
  reprice_cooldown_until?: string | null
  user_hold_date?: string | null
  /** Wave 2 (A2): Tier 3 protective exit in progress */
  exit_active?: boolean
  status:
    | 'waiting'
    | 'staged'
    | 'submitted'
    | 'armed'
    | 'exiting'
    | 'cancel_pending'
    | 'unknown'
    | 'filled'
}

export interface BotItem {
  id: string
  name: string
  symbol: string
  strategy_type: StrategyType
  execution_mode: ExecutionMode
  anchor_mode: AnchorMode
  status: BotStatus
  is_paused?: boolean
  buy_paused?: boolean
  pause_reason?: string | null
  disposition_buy_hold?: boolean
  /** Red-team P1-2/P1-15: `corporate_action` = buys halted by an unconfirmed reference-price change */
  buy_pause_reason?: string | null
  /** Last detected corporate action awaiting the user's confirmation */
  corporate_action_note?: string
  auto_resume_at?: string | null
  auto_recovery_attempts?: number
  budget_usd: number
  tranche_weights: number[]
  buy_drops_pct: number[]
  tp1_pct: number
  tp2_pct: number
  trailing_stop_pct: number
  skim_ratio_pct: number
  slippage_limit_pct: number
  auto_reset_cycle: boolean
  reference_high: number
  t1_anchor_price: number | null
  total_shares: number
  avg_cost: number
  total_cost_basis: number
  trailing_high_price: number
  trailing_armed: boolean
  cycle_count: number
  realized_profit_usd: number
  skimmed_profit_usd: number
  fees_paid_usd: number
  tranches: TrancheState[]
  tp_tiers: TakeProfitTierState[]
  created_at: string
  updated_at: string
  // Enriched live fields
  current_price: number | null
  change_pct: number | null
  drawdown_from_high_pct: number | null
  quote_unavailable?: boolean
  is_simulated_override: boolean
  market_value_usd: number
  unrealized_pnl_usd: number
  unrealized_pnl_pct: number
  // Custom ETF bot: `symbol` is the ETF ticker, every price is synthetic NAV, total_shares sums the constituents.
  // Never derive money from total_shares x current_price for these bots.
  custom_etf_id?: string | null
  etf_constituents?: CustomETFConstituentItem[]
  custom_etf_name?: string
  nav_verified?: boolean
  nav_unverified_reason?: string
  etf_gap_count?: number
  classic_grid?: ClassicGridConfig | null
}

export interface TWOrderLegInfo {
  order_lot: 'Common' | 'IntradayOdd'
  quantity: number
  common_lots?: number
  gross_twd: number
  commission_twd: number
  tax_twd: number
  total_fee_twd: number
}

export interface FeeBreakdown {
  action: 'BUY' | 'SELL'
  quantity: number
  unit_price: number
  gross_order_value_usd: number
  applied_fee_rate_pct: number
  is_overflow_rate: boolean
  monthly_used_before_usd: number
  monthly_used_after_usd: number
  monthly_cap_usd: number
  commission_usd: number
  taf_fee_usd: number
  sec_fee_usd: number
  tax_usd?: number
  currency?: CurrencyType
  tw_lot_strategy?: string | null
  tw_lot_summary_zh?: string | null
  tw_saved_fee_twd?: number
  tw_legs?: TWOrderLegInfo[]
  total_fees_usd: number
  net_settlement_usd: number
  cash_delta_usd: number
  warning: string | null
}

export interface ManualPositionItem {
  symbol: string
  shares: number
  avg_cost: number
  total_cost_basis: number
  realized_pnl_usd: number
  updated_at: string
  current_price: number | null
  change_pct: number | null
  quote_unavailable?: boolean
  market_value_usd: number
  unrealized_pnl_usd: number
  unrealized_pnl_pct: number
}

export interface SpotPreviewResult {
  symbol: string
  quote: Quote
  fees: FeeBreakdown
  broker_cash_usd: number
  local_free_cash_usd?: number
  effective_free_cash_usd?: number
  broker_available_cash_usd?: number | null
  effective_required_usd?: number
  buy_cash_reserve_usd?: number
  active_bots_reserve_usd?: number
  protect_active_bot_reserve?: boolean
  anti_default_block_code?: string
  anti_default_block_reason?: string
  remaining_cash_after_usd: number
  held_shares: number
  held_avg_cost: number
  sufficient_funds: boolean
  sufficient_shares: boolean
  /** Sellable right now (excludes today's T+0 shares) */
  sufficient_shares_now?: boolean
  insufficient_shares_reason?: string | null
  t0_locked_shares?: number
  immediate_quantity?: number
  t1_deferred_quantity?: number
  target_et_date?: string
  scheduled_open_tw?: string
  estimated_realized_pnl_usd: number | null
  max_buyable_shares: number
}

export interface SpotSplitExpectation {
  expected_immediate_shares: number
  expected_deferred_shares: number
  expected_deferred_trade_date?: string
}

export interface SpotExecutionSummary {
  executed_quantity: number
  booked_notional_usd: number
  booked_fee_usd: number
  remaining_quantity: number
  estimated_remaining_settlement_usd: number
  estimate_unavailable?: boolean
  unknown_shares?: number
  canceled_shares?: number
  rejected_shares?: number
  blocked_shares?: number
  unsent_shares?: number
}

export interface SpotOrderResult {
  definitely_unsent?: boolean
  detail?: string
  order?: OrderRecord | null
  split_orders?: OrderRecord[]
  split_legs_count?: number
  execution_summary?: SpotExecutionSummary
  requested_quantity?: number
  sent_quantity?: number
  filled_quantity?: number
  failed_quantity?: number
  partial_failure?: boolean
  partially_sent?: boolean
  blocked?: { quantity?: number; block_code?: string; reason?: string }[]
  submitted?: boolean
  filled?: boolean
  cancelled?: boolean
  unknown?: boolean
  message?: string
  queued?: boolean
  compensation?: Partial<QueuedCompensationOrder>
  wait_code?: string
  immediate_quantity?: number
  t1_deferred_quantity?: number
}

// The server compares the complete revision, including the unformatted ledger amounts.
export interface ReviewRevision {
  order_id: string
  updated_at: string
  status: string
  filled_qty: number
  gross: number
  fee: number
  cumulative: number
  fee_verified: boolean
  tentative: boolean
  reversed: boolean
  snapshot?: string
}

export interface OrderRecord {
  id: string
  intent_id?: string | null
  broker_order_id: string
  broker_type: BrokerType
  bot_id: string | null
  bot_name: string | null
  leg_type?: 'tranche' | 'tp_tier' | 'spot' | 'manual_bot' | 'custom_etf' | null
  leg_index?: number
  etf_basket_id?: string | null
  custom_etf_id?: string | null
  comp_id?: string | null
  idempotency_key?: string | null
  symbol: string
  action: 'BUY' | 'SELL'
  order_type: 'LMT' | 'MKT'
  tif: TifType
  quantity: number
  filled_quantity?: number
  limit_price: number
  fill_price: number | null
  tentative_fill_price?: boolean
  review_kind?: 'cancel_unverified' | 'price_conflict' | 'deal_anomaly' | 'tentative_price' | string
  pricing_requires_deals?: boolean
  reject_category?: string
  fee_manually_verified?: boolean
  next_cancel_retry_at?: string | null
  last_fractional_qty?: number | null
  manually_filled?: boolean
  manual_fill_reversed?: boolean
  review_revision?: ReviewRevision
  notional_usd: number
  fee_usd: number
  booked_fee_usd: number
  status:
    | 'pending_submit'
    | 'submitted'
    | 'partially_filled'
    | 'cancel_pending'
    | 'unknown'
    | 'needs_review'
    | 'filled'
    | 'cancelled'
    | 'rejected'
    | 'expired'
  note: string
  mkt_reprice_requested?: boolean
  mkt_reprice_done?: boolean
  mkt_reprice_anchor_price?: number | null
  created_at: string
  updated_at?: string | null
}

export interface CashflowEntry {
  id: string
  bot_id: string
  bot_name: string
  symbol: string
  cycle_count: number
  tier_label: string
  shares_sold: number
  avg_cost: number
  sell_price: number
  gross_proceeds_usd: number
  fee_usd: number
  realized_profit_usd: number
  principal_returned_usd: number
  profit_skimmed_usd: number
  profit_compounded_usd: number
  created_at: string
}

export interface PoolAllocation {
  total_capital_usd: number
  core_stock_target_pct: number
  emergency_reserve_target_pct: number
  wide_grid_target_pct: number
  emergency_cash_usd: number
  broker_cash_usd: number
  skimmed_cash_pool_usd: number
  sgov_parked_usd: number
  balance_confirmed?: boolean | null
  version?: number
}

export type PoolPatchPayload = Partial<Omit<PoolAllocation, 'version' | 'balance_confirmed'>> & {
  expected_version?: number
  confirm_balance?: boolean
}

export type SettingsPatchPayload = Partial<AppSettings> & {
  confirm_live_switch?: boolean
}

export interface BrokerStatus {
  broker_type: BrokerType
  connected: boolean
  account_id: string
  mode_label: string
  shioaji_installed: boolean
  supports_us_subbrokerage: boolean
  market?: MarketType
  currency?: CurrencyType
  subscribed_count?: number
  subscription_limit?: number
  usage_bytes?: number | null
  usage_limit_bytes?: number | null
  usage_remaining_bytes?: number | null
  usage_connections?: number | null
  /** Active SinoPac `snapshots()` calls since connect (push-first: browsing never adds to this) */
  snapshot_requests?: number
  snapshot_symbols_requested?: number
  /** Browse reads served by free sources (TWSE MIS / Yahoo) instead of SinoPac */
  free_quote_requests?: number
  browse_cache_hits?: number
  quiet_hold_hits?: number
  quote_quiet_mode?: boolean
  degraded?: boolean
  quote_fallback_active?: boolean
  /** SinoPac CA certificate expiry (ISO date), days left, <=30-day warning, expired */
  ca_expire_at?: string | null
  ca_days_left?: number | null
  ca_expiry_warning?: boolean
  ca_expired?: boolean
  /** 06:00–08:00 TW SinoPac daily maintenance window (silent reconnect) */
  maintenance_window?: boolean
  message: string
}

export interface AppSettings {
  broker_type: BrokerType
  account_label?: string
  color_scheme: ColorScheme
  kill_switch: boolean
  fee_rate_pct: number
  monthly_fee_cap_usd: number
  overflow_fee_rate_pct?: number
  overflow_min_fee_usd?: number
  taf_fee_per_share_usd?: number
  taf_max_fee_usd?: number
  sec_fee_rate_per_million?: number
  tw_fee_discount?: number
  tw_odd_lot_min_fee_twd?: number
  tw_common_lot_min_fee_twd?: number
  tw_stock_tax_rate_pct?: number
  tw_etf_tax_rate_pct?: number
  default_currency: 'USD' | 'TWD'
  open_buffer_minutes?: number
  max_buy_gap_chase_pct?: number
  max_sell_gap_drop_pct?: number
  protect_sell_avg_cost?: boolean
  enforce_rth_in_paper?: boolean
  proximity_stage_pct?: number
  proximity_withdraw_pct?: number
  approach_alert_pct?: number
  velocity_guard_enabled?: boolean
  velocity_threshold_pct?: number
  velocity_window_minutes?: number
  velocity_reversal_pct?: number
  velocity_cooldown_minutes?: number
  reconcile_interval_minutes?: number
  cash_reconcile_tolerance_usd?: number
  auto_sync_broker_cash?: boolean
  strict_live_balance_check?: boolean
  block_buy_on_cash_mismatch?: boolean
  protect_active_bot_reserve?: boolean
  buy_cash_buffer_pct?: number
  shioaji_api_key: string
  shioaji_secret_key: string
  shioaji_ca_path: string
  shioaji_ca_password: string
  shioaji_person_id: string
  shioaji_simulation: boolean
  telegram_bot_token: string
  telegram_chat_id: string
  has_pin?: boolean
  access_pin?: string
}

export interface MarketSessionInfo {
  session:
    | 'rth'
    | 'rth_open_buffer'
    | 'pre_market'
    | 'after_hours'
    | 'overnight_23h'
    | 'settlement_pause'
    | 'weekend'
    | 'holiday'
  label_zh: string
  is_rth: boolean
  is_open_buffer: boolean
  can_execute_rth_now: boolean
  is_preopen_digest_window: boolean
  is_dst: boolean
  rth_hours_tw: string
  et_time_str: string
  tw_time_str: string
  next_rth_exec_tw: string
  next_rth_exec_iso: string
  seconds_until_rth_exec: number
  open_buffer_minutes: number
  et_date_str?: string
  effective_et_date_str?: string
  market?: MarketType
  is_closing_auction?: boolean
  /** Wave 2 (B7): TW 08:30–09:00 pre-open auction (real ROD limits are sent) */
  is_preopen_auction?: boolean
}

export interface QueuedCompensationOrder {
  id: string
  idempotency_key?: string | null
  source: 'bot' | 'spot' | 'custom_etf'
  bot_id: string | null
  bot_name: string | null
  symbol: string
  action: 'BUY' | 'SELL'
  order_type?: 'LMT' | 'MKT'
  leg_type: 'tranche' | 'tp_tier' | 'spot' | 'custom_etf' | 'manual_bot'
  leg_index: number
  etf_basket_id?: string | null
  etf_trade_action?: 'BUY' | 'SELL' | 'REBALANCE' | null
  custom_etf_id?: string | null
  is_gap_fill?: boolean
  retry_count?: number
  next_retry_at?: string | null
  quantity: number
  planned_exec_qty?: number | null
  budget_cap_usd: number
  basket_budget_usd?: number
  original_trigger_price: number
  max_chase_pct: number
  max_drop_pct?: number
  min_sell_floor_price?: number | null
  resting_limit_price?: number | null
  max_buy_limit_price?: number | null
  // Wave 2 (A1/A9/A11): persistent manual intent (rolled every unfilled trading day, max 30 real trading days)
  intent_id?: string | null
  intent_days_used?: number
  intent_max_days?: number
  intent_origin_date?: string | null
  cap_mode?: 'fixed' | 'ref_plus_pct' | 'best_open'
  wait_code?: string
  target_et_date?: string | null
  slippage_limit_pct: number
  tif: TifType
  execution_mode: ExecutionMode
  reason: string
  note: string
  queued_session: string
  scheduled_open_tw: string
  status:
    | 'queued'
    | 'processing'
    | 'resting_limit' // legacy rows only (migrated to real limit orders)
    | 'executed'
    | 'converted_to_signal'
    | 'cancelled_gap_chase' // legacy rows only: gaps never cancel an intent anymore
    | 'cancelled_gap_drop' // legacy rows only
    | 'expired_unfilled'
    | 'cancelled_user'
    | 'cancelled'
    | 'expired'
    | 'failed'
  resolution_note: string
  created_at: string
  resolved_at: string | null
}

export interface DashboardSummary {
  usd_twd_rate: number
  total_net_worth_usd: number
  total_holdings_value_usd: number
  bot_holdings_value_usd: number
  wide_grid_market_value_usd: number
  core_stock_market_value_usd: number
  manual_positions_market_value_usd: number
  custom_etfs_market_value_usd?: number
  custom_etfs_count?: number
  available_broker_cash_usd: number
  staged_buy_reserved_usd?: number
  free_unencumbered_cash_usd?: number
  staged_orders_count?: number
  open_orders_count?: number
  software_monitored_orders_count?: number
  total_cash_all_usd: number
  total_unrealized_pnl_usd: number
  total_realized_pnl_usd: number
  total_skimmed_profit_usd: number
  monthly_traded_volume_usd: number
  monthly_fee_cap_usd: number
  monthly_quota_pct: number
  active_bots_count: number
  queued_compensation_count?: number
  resting_compensation_count?: number
  valuation_uses_cost_fallback?: boolean
  valuation_stale?: boolean
  valuation_as_of?: string | null
  balance_unconfirmed?: boolean
  valuation_incomplete?: boolean
}

export interface PositionMismatchItem {
  symbol: string
  local_shares: number
  broker_shares: number
  diff_shares: number
}

export interface CashReconciliationReport {
  supported: boolean
  status: 'matched' | 'mismatch' | 'synced' | 'unverified' | 'unsupported' | 'paper_simulated' | 'unavailable'
  currency: string
  local_broker_cash_usd: number
  local_skimmed_pool_usd: number
  local_expected_broker_usd: number
  local_reserved_buy_usd: number
  broker_available_cash_usd: number | null
  broker_total_cash_usd: number | null
  effective_broker_cash_usd?: number | null
  pending_settlement_usd: number
  diff_usd: number
  adjusted_diff_usd?: number
  tolerance_usd: number
  auto_synced: boolean
  settlement_fallback?: boolean
  tw_t0_debit_unconfirmed?: boolean
  tw_t0_pending_amount_twd?: number
  tw_t0_pending_side?: 'pay' | 'recv' | ''
  tw_t0_manual_confirm_recommended?: boolean
  message: string
}

export interface AccountReconciliation {
  status: 'matched' | 'mismatch' | 'paper_simulated' | 'unavailable' | 'unverified'
  positions_verified?: boolean
  last_sync_at: string | null
  open_orders_count: number
  needs_review_count?: number
  corrupt_bots_count?: number
  corrupt_manual_positions_count?: number
  corrupt_manual_positions_warning?: string
  corrupt_custom_etfs_count?: number
  corrupt_custom_etfs_warning?: string
  mismatches: PositionMismatchItem[]
  cash?: CashReconciliationReport
  paper_demo_warning?: string
  message: string
}

export type ReconciliationReport = AccountReconciliation

export interface AccountInfo {
  account_id: BrokerType
  label: string
  broker_type: BrokerType
  market?: MarketType
  currency?: CurrencyType
  is_live: boolean
  is_paper: boolean
  is_simulation?: boolean
  db_file: string
}

/** Amounts and counts are `null` when the account's ledger could not be read (`summary_error`). */
export interface GlobalLiveAccountBreakdown {
  account_id: BrokerType
  label: string
  market: MarketType
  currency: CurrencyType
  connected: boolean
  has_credentials: boolean
  balance_unconfirmed: boolean
  valuation_uses_cost_fallback: boolean
  valuation_stale: boolean
  valuation_incomplete: boolean
  kill_switch: boolean
  kill_switch_unknown: boolean
  summary_error: string | null
  net_worth_native: number | null
  holdings_value_native: number | null
  broker_cash_native: number | null
  emergency_cash_native: number | null
  skimmed_cash_pool_native: number | null
  sgov_parked_native: number | null
  net_worth_usd: number | null
  net_worth_twd: number | null
  holdings_value_usd: number | null
  broker_cash_usd: number | null
  emergency_cash_usd: number | null
  skimmed_cash_pool_usd: number | null
  sgov_parked_usd: number | null
  /** Share of the total live net worth; `null` while the total is unknown, incomplete or not positive. */
  share_pct: number | null
  positions_count: number | null
  active_bots_count: number | null
  open_orders_count: number | null
}

export interface GlobalLiveSummary {
  total_net_worth_usd: number | null
  total_net_worth_twd?: number | null
  us_live_net_worth_usd?: number | null
  tw_live_net_worth_twd?: number | null
  total_holdings_value_usd: number | null
  broker_cash_usd: number | null
  emergency_cash_usd: number | null
  skimmed_cash_pool_usd: number | null
  sgov_parked_usd: number | null
  usd_twd_rate?: number | null
  accounts_count: number
  included_account_ids: BrokerType[]
  excluded_simulation_account_ids: BrokerType[]
  excluded_non_live_account_ids: BrokerType[]
  valuation_uses_cost_fallback?: boolean
  valuation_stale?: boolean
  valuation_as_of?: string | null
  balance_unconfirmed?: boolean
  degraded: boolean
  degraded_reason: string
  live_accounts?: GlobalLiveAccountBreakdown[]
}

export interface AccountSummary {
  account_id: BrokerType
  label: string
  default_label: string
  broker_type: BrokerType
  market?: MarketType
  currency?: CurrencyType
  is_active: boolean
  is_live: boolean
  is_paper: boolean
  is_simulation?: boolean
  is_monitored_in_background: boolean
  kill_switch: boolean
  kill_switch_in_memory_only?: boolean
  kill_switch_state?: 'on' | 'off' | 'on_memory_only' | 'unknown'
  kill_switch_unknown?: boolean
  has_credentials: boolean
  connected: boolean
  broker_healthy: boolean
  broker_account_id: string
  broker_message: string
  subscribed_count?: number
  subscription_limit?: number
  usage_bytes?: number | null
  usage_limit_bytes?: number | null
  usage_remaining_bytes?: number | null
  usage_connections?: number | null
  broker_cash_native?: number
  emergency_cash_native?: number
  skimmed_cash_pool_native?: number
  sgov_parked_native?: number
  holdings_value_native?: number | null
  net_worth_native?: number | null
  broker_cash_usd: number
  emergency_cash_usd: number
  skimmed_cash_pool_usd: number
  sgov_parked_usd: number
  holdings_value_usd?: number | null
  net_worth_usd?: number | null
  valuation_uses_cost_fallback?: boolean
  valuation_stale?: boolean
  valuation_as_of?: string | null
  balance_unconfirmed?: boolean
  corrupt_etfs_count?: number
  valuation_incomplete?: boolean
  bots_count: number
  active_bots_count: number
  custom_etfs_count?: number
  positions_count: number
  open_orders_count: number
  needs_review_count: number
  queued_compensation_count: number
  reconciliation_status: string
  db_file: string
  summary_error?: string
  monitor_status?: string
  monitor_last_error?: string
}

export interface AccountsResponse {
  active_account_id: BrokerType
  legacy_credentials_need_assignment?: boolean
  accounts: AccountSummary[]
  global_live_summary?: GlobalLiveSummary
}

export interface AntiDefaultGuardStatus {
  strict_live_balance_check: boolean
  block_buy_on_cash_mismatch: boolean
  buy_cash_buffer_pct: number
  supports_live_balance_check: boolean
  local_free_cash_usd: number
  broker_available_cash_usd: number | null
  effective_free_cash_usd: number
  cash_block_active: boolean
  cash_block_reason: string
  cash_insufficient_orders?: Array<{
    symbol: string
    required_net_usd: number
    reason: string
  }>
}

export interface DashboardSnapshot {
  account?: AccountInfo
  global_live_summary?: GlobalLiveSummary
  broker: BrokerStatus
  market_session?: MarketSessionInfo
  reconciliation?: ReconciliationReport
  anti_default_guard?: AntiDefaultGuardStatus
  settings: AppSettings
  pools: PoolAllocation
  summary: DashboardSummary
  bots: BotItem[]
  custom_etfs?: CustomETFItem[]
  manual_positions: ManualPositionItem[]
  compensation_queue?: QueuedCompensationOrder[]
  /** Wave 2 (A5): velocity brake removed — always an empty object (kept for API compatibility). */
  velocity_guards?: Record<string, never>
  price_overrides: Record<string, number>
}

export interface WatchlistItem {
  symbol: string
  name_zh: string
  theme: string
  category: 'wide_grid' | 'core_stock' | 'parking' | 'custom_etf'
  price: number
  change_pct: number
  high_52w: number
  low_52w: number
  drawdown_pct: number
  tag: string
  is_simulated_override: boolean
  source?: string
  is_stale?: boolean
  quote_unavailable?: boolean
  sparkline?: number[]
  is_custom_etf?: boolean
  custom_etf_id?: string | null
  constituent_count?: number
}

export interface KBar {
  time: string
  open: number
  high: number
  low: number
  close: number
  volume: number
}

export interface Quote {
  symbol: string
  price: number
  prev_close: number
  change_pct: number
  high_52w: number
  low_52w: number
  drawdown_pct: number
  timestamp: string
  source: string
  is_override: boolean
  is_stale?: boolean
  high_52w_is_live?: boolean
  extended_price?: number | null
  extended_change_pct?: number | null
  extended_session?: 'pre' | 'post' | null
  extended_hours_supported?: boolean
  rth_session_ready?: boolean
  is_halted?: boolean
}

export interface PreviewResult {
  immediate_tranches: number[]
  immediate_cost_usd: number
  untradable_reason: string
  current_price: number
  reference_high: number
  tranches: TrancheState[]
  total_planned_shares: number
  total_deployed_usd: number
  total_estimated_fee_usd: number
  leftover_cash_usd: number
  blended_avg_cost_all_filled: number
  tp_preview_after_t1: TakeProfitTierState[]
  tp_preview_all_filled: TakeProfitTierState[]
  // Custom ETF bots only
  is_custom_etf?: boolean
  custom_etf_id?: string | null
  etf_ticker?: string
  etf_name?: string
  budget_sufficient?: boolean
  min_budget_usd?: number
  budget_shortfalls?: ETFBudgetShortfall[]
}

export interface ETFBudgetShortfall {
  tranche_index: number
  symbol: string
  name_zh: string
  leg_budget_usd: number
  est_price: number
  one_share_cost_usd: number
}

export interface ManualOrderLeg {
  event?: string
  status?: string
  comp_id?: string | null
  idempotency_key?: string | null
  unknown?: boolean
  symbol?: string
  quantity?: number
  filled_quantity?: number
  filled_shares?: number
  retry_queued?: boolean
  message?: string
  order?: OrderRecord | null
  orders?: OrderRecord[]
}

export type ManualCompensation = Partial<QueuedCompensationOrder> & { limit_price?: number | null }

export interface BotManualOrderResult extends ManualOrderLeg {
  split_results?: ManualOrderLeg[]
  partial_failure?: boolean
  requested_quantity?: number
  sent_quantity?: number
  failed_quantity?: number
  split_orders?: OrderRecord[]
  split_legs_count?: number
  t1_queued_quantity?: number
  t1_compensation?: ManualCompensation | null
  today_compensation?: ManualCompensation | null
  compensation?: ManualCompensation | null
  idempotent_replay?: boolean
  queued?: boolean
  // Custom ETF bots only
  etf_basket?: boolean
  etf_basket_id?: string | null
  basket_id?: string | null
  has_pending_gap_intent?: boolean
  idempotency_key?: string
  planned_count?: number
  unknown_count?: number
  queued_count?: number
  queued_comp_ids?: string[]
  queued_shares?: number
  queued_compensations?: ManualCompensation[]
  skipped_count?: number
  skipped_halted_symbols?: string[]
  skipped_symbols?: string[]
  ticker?: string
  legs?: (Omit<CustomETFTradeLegResult, 'order' | 'message'> & ManualOrderLeg)[]
}

export interface BipartisanThemeConstituent {
  symbol: string
  name_zh: string
  role: string
  target_weight_pct: number
  current_price?: number
  change_pct?: number
  is_stale?: boolean
}

export interface BipartisanETFTheme {
  id: string
  suggested_ticker: string
  name: string
  category_badge: string
  bipartisan_thesis: string
  recommended_min_budget_usd?: number
  constituents: BipartisanThemeConstituent[]
  day_change_pct?: number
}

export interface CustomETFConstituentItem {
  symbol: string
  name_zh: string
  role: string
  target_weight_pct: number
  shares: number
  avg_cost: number
  total_cost_basis: number
  realized_pnl_usd: number
  fees_paid_usd: number
  // Enriched live fields
  current_price: number | null
  change_pct: number | null
  quote_unavailable?: boolean
  is_stale?: boolean
  is_simulated_override?: boolean
  market_value_usd: number
  unrealized_pnl_usd: number
  unrealized_pnl_pct: number
  actual_weight_pct: number
  drift_pct: number
  free_sell_shares: number
  open_orders_count?: number
  queued_count?: number
}

export interface CustomETFItem {
  id: string
  ticker: string
  name: string
  theme_id: string
  theme_label: string
  bipartisan_thesis: string
  broker_mode: BrokerType
  slippage_limit_pct: number
  constituents: CustomETFConstituentItem[]
  base_nav: number
  base_prices: Record<string, number>
  realized_pnl_usd: number
  fees_paid_usd: number
  created_at: string
  updated_at: string
  // Enriched live fields
  virtual_nav: number
  nav_return_pct: number
  nav_verified?: boolean
  nav_unverified_reason?: string
  day_change_pct: number
  total_shares: number
  market_value_usd: number
  total_market_value_usd: number
  total_cost_basis_usd: number
  unrealized_pnl_usd: number
  unrealized_pnl_pct: number
  max_abs_drift_pct: number
  open_orders_count: number
  needs_review_count: number
  queued_comps_count?: number
  has_cancellable_remainder?: boolean
  has_pending_resume?: boolean
  has_unclear_orders?: boolean
}

export interface CustomETFPlannedLeg {
  leg_index: number
  symbol: string
  name_zh: string
  role: string
  action: 'BUY' | 'SELL' | 'HOLD'
  target_weight_pct: number
  current_price: number
  limit_price: number
  tradable: boolean
  held_shares: number
  current_shares?: number
  free_sell_shares: number
  planned_shares: number
  estimated_notional_usd: number
  estimated_fee_usd: number
  net_settlement_usd: number
  tw_lot_summary_zh?: string | null
  tw_saved_fee_twd?: number
  tw_legs?: TWOrderLegInfo[]
  actual_weight_pct: number
  skipped_reason: string
}

export interface CustomETFTradePreview {
  etf_id: string
  ticker: string
  name: string
  action: 'BUY' | 'SELL' | 'REBALANCE'
  tif: TifType
  slippage_limit_pct: number
  budget_usd?: number
  sell_ratio_pct?: number
  legs: CustomETFPlannedLeg[]
  executable_legs_count: number
  total_buy_notional_usd: number
  total_sell_notional_usd: number
  total_fees_usd: number
  total_buy_net_usd: number
  total_sell_net_usd: number
  unallocated_cash_usd: number
  free_broker_cash_usd: number
  local_free_cash_usd?: number
  active_bots_reserve_usd?: number
  protect_active_bot_reserve?: boolean
  anti_default_block_code?: string
  anti_default_block_reason?: string
  sufficient_funds: boolean
  has_untradable?: boolean
  has_untradable_quotes?: boolean
  open_orders_count: number
  queued_comps_count?: number
  has_cancellable_remainder?: boolean
  has_pending_resume?: boolean
  has_unclear_orders?: boolean
  will_queue_for_open?: boolean
  scheduled_open_tw?: string
  warnings: string[]
}

export interface CustomETFTradeLegResult {
  symbol: string
  idempotency_key?: string | null
  action: 'BUY' | 'SELL'
  quantity: number
  filled_shares?: number
  working_shares?: number
  limit_price: number
  fill_price: number | null
  status: string
  order: OrderRecord | null
  compensation_id?: string | null
  compensation_idempotency_key?: string | null
  compensation_status?: string | null
  message: string
}

export interface CustomETFTradeResult {
  event?: string
  idempotency_key?: string
  intent_id?: string | null
  cancelled?: boolean
  resumable?: boolean
  has_pending_resume?: boolean
  has_cancellable_remainder?: boolean
  has_unclear_orders?: boolean
  etf_id: string
  ticker: string
  action: 'BUY' | 'SELL' | 'REBALANCE'
  queued?: boolean
  queued_count?: number
  etf_basket_id?: string | null
  scheduled_open_tw?: string | null
  compensations?: (Omit<QueuedCompensationOrder, 'status'> & { status: string; order?: OrderRecord | null })[]
  legs: CustomETFTradeLegResult[]
  planned_count: number
  filled_count: number
  submitted_count: number
  partially_filled_count?: number
  working_count?: number
  filled_shares?: number
  working_shares?: number
  unknown_count: number
  rejected_count: number
  cancelled_count: number
  partial_cancelled_count?: number
  skipped_count: number
  unknown: boolean
  message: string
  aborted_reason: string
  broker_cash_usd: number
  etf: CustomETFItem
  idempotent_replay?: boolean
}

/** Long-range chart windows (calendar based). `max` = all available free history. */
export type KBarRangeKey = '1m' | '3m' | '6m' | '1y' | '3y' | '5y' | '10y' | 'max'

/** `yahoo` = free Yahoo chart API; `finmind` / `stooq` = free backup history sources */
export type KBarDataSource = 'yahoo' | 'finmind' | 'stooq' | 'broker' | 'simulated' | 'unavailable'

export interface KBarHistoryMeta {
  range: KBarRangeKey | null
  history_source: string
  cache_hit: boolean
  start_date: string | null
  end_date: string | null
  bar_count: number
  live_source: string
  live_stitched: boolean
}

export interface SymbolKBarResponse {
  symbol: string
  quote: Quote
  bars: KBar[]
  data_source?: KBarDataSource
  history?: KBarHistoryMeta
}

export interface CustomETFKBarPoint {
  time: string
  value: number
}

export interface CustomETFKBarStats {
  start_date: string
  end_date: string
  bar_count: number
  period_open: number
  period_close: number
  period_return_pct: number
  period_high: number
  period_low: number
  latest_change_pct: number
  max_drawdown_pct: number
  annualized_volatility_pct: number | null
}

export interface CustomETFKBarResponse {
  etf_id?: string
  theme_id?: string
  ticker: string
  name: string
  days: number
  virtual_nav: number
  nav_verified?: boolean
  day_change_pct: number
  data_source: KBarDataSource
  range?: KBarRangeKey | null
  /** Real common coverage start across all included constituents (late IPOs clamp it forward) */
  coverage_start_date?: string
  requested_start_date?: string | null
  limited_by_listing?: boolean
  bars: KBar[]
  ma5: CustomETFKBarPoint[]
  ma20: CustomETFKBarPoint[]
  ma60: CustomETFKBarPoint[]
  included_symbols: string[]
  missing_symbols: string[]
  coverage_weight_pct: number
  nav_anchored: boolean
  uses_base_prices?: boolean
  base_nav: number
  cost_basis_nav: number | null
  high_52w?: number
  low_52w?: number
  drawdown_pct?: number
  stats: CustomETFKBarStats | null
  warnings: string[]
}

export type PositionProtectionKind =
  | 'take_profit'
  | 'stop_loss'
  | 'trailing_profit'
  | 'trailing_stop'

export type PositionProtectionQtyMode = 'percent' | 'shares'
export type PositionProtectionExecType = 'protective_lmt' | 'market'
export type PositionProtectionStatus = 'active' | 'triggered' | 'filled' | 'cancelled' | 'failed'

export interface PositionProtectionRule {
  id: string
  kind: PositionProtectionKind
  label: string
  trigger_price: number | null
  activation_price: number | null
  trailing_pct: number | null
  trailing_armed: boolean
  high_water_mark: number | null
  qty_mode: PositionProtectionQtyMode
  qty_pct: number | null
  qty_shares: number | null
  exec_type: PositionProtectionExecType
  slippage_pct: number
  status: PositionProtectionStatus
  trigger_attempt?: number
  linked_order_ids?: string[]
  linked_comp_id?: string | null
  filled_shares: number
  avg_fill_price: number | null
  triggered_price: number | null
  triggered_at: string | null
  completed_at: string | null
  next_retry_at?: string | null
  consecutive_rejects?: number
  last_error: string
  created_at: string
  updated_at: string
}

export interface PositionProtectionPlan {
  symbol: string
  base_shares: number
  base_avg_cost: number
  rules: PositionProtectionRule[]
  updated_at: string
}

export interface PositionProtectionRuleInput {
  id?: string
  kind: PositionProtectionKind
  label?: string
  trigger_price?: number | null
  activation_price?: number | null
  trailing_pct?: number | null
  qty_mode: PositionProtectionQtyMode
  qty_pct?: number | null
  qty_shares?: number | null
  exec_type: PositionProtectionExecType
  slippage_pct?: number
}

export interface PositionProtectionSavePayload {
  rules: PositionProtectionRuleInput[]
  allow_immediate_trigger?: boolean
  clear_history?: boolean
  expected_updated_at?: string | null
  removed_ids?: string[]
  rebase?: boolean
}

export interface ScreenerStockItem {
  market: MarketType
  symbol: string
  name: string
  name_en: string
  sector: string
  asset_type: 'stock' | 'etf'
  exchange: string
  price: number | null
  change_pct: number | null
  high_52w: number | null
  drawdown_52w_pct: number | null
  pe: number | null
  pb: number | null
  dividend_yield_pct: number | null
  revenue_yoy_pct: number | null
  gross_margin_pct: number | null
  roe_pct: number | null
  market_cap_m: number | null
  volume: number | null
  in_watchlist: boolean
  updated_at: string
}

export interface ScreenerSectorCount {
  sector: string
  count: number
}

export interface ScreenerPreset {
  id: string
  label: string
  description: string
}

export interface ScreenerMeta {
  last_refresh: string
  last_error: string
  count: number
  refreshing: boolean
}

export interface ScreenerResponse {
  market: MarketType
  total: number
  limit: number
  offset: number
  items: ScreenerStockItem[]
  sectors: ScreenerSectorCount[]
  presets: ScreenerPreset[]
  watchlist_symbols: string[]
  meta: ScreenerMeta
}

export interface ScreenerQueryParams {
  market?: MarketType
  q?: string
  sector?: string
  asset_type?: 'all' | 'stock' | 'etf'
  preset?: string
  only_watchlist?: boolean
  pe_min?: number | null
  pe_max?: number | null
  pb_min?: number | null
  pb_max?: number | null
  yield_min?: number | null
  rev_yoy_min?: number | null
  gross_margin_min?: number | null
  roe_min?: number | null
  market_cap_min_m?: number | null
  drawdown_max?: number | null
  change_min?: number | null
  change_max?: number | null
  sort_by?: string
  sort_dir?: 'asc' | 'desc'
  limit?: number
  offset?: number
}

export interface SafeWithdrawableInfo {
  currency: CurrencyType
  is_live: boolean
  broker_verified: boolean
  settlement_fallback?: boolean
  balance_source: string
  safe_withdrawable_usd: number
  safe_after_bots_usd: number
  broker_available_cash_usd: number | null
  broker_total_cash_usd: number | null
  effective_broker_cash_usd: number | null
  pending_payable_usd: number
  pending_receivable_usd: number
  buy_reservations_usd: number
  active_bots_reserve_usd: number
  skimmed_cash_pool_usd: number
  local_broker_cash_usd: number
  local_expected_broker_usd: number
  cash_diff_usd: number | null
  buy_settlements_prefunded: boolean
  open_orders_count: number
  needs_review_count: number
  unpriced_buys_count: number
  note: string
}

export interface AcknowledgeCashDeficitResult {
  ok: boolean
  currency: CurrencyType
  reason: string
  reduce_total_capital: boolean
  previous_broker_cash_usd: number
  new_broker_cash_usd: number
  previous_skimmed_pool_usd: number
  new_skimmed_pool_usd: number
  delta_usd: number
  effective_broker_cash_usd: number
  buy_reservations_usd: number
  short_for_open_orders: boolean
  shortfall_for_open_orders_usd: number
  ledger_entry_id: string
  message: string
  reconciliation?: AccountReconciliation
}

// Stage 2: Pionex-Style Classic Spot Grid Bot + Profit Extraction
export interface ClassicGridLevel {
  index: number
  buy_price: number
  sell_price: number
  holding_shares: number
  entry_price: number
  entry_fee_usd: number
  active_buy_order_id?: string | null
  active_sell_order_id?: string | null
  completed_cycles: number
}

export interface ClassicGridConfig {
  lower_price: number
  upper_price: number
  grid_count: number
  grid_mode: ClassicGridMode
  trigger_price?: number | null
  trigger_direction_down: boolean
  trigger_activated: boolean
  take_profit_price?: number | null
  stop_loss_price?: number | null
  initial_buy_enabled: boolean
  initial_buy_done: boolean
  trailing_up_enabled: boolean
  trailing_up_cap_price?: number | null
  trailing_up_count?: number
  per_grid_shares: number
  grid_prices: number[]
  levels: ClassicGridLevel[]
  realized_grid_profit_usd: number
  extracted_profit_usd: number
  withdrawable_grid_profit_usd: number
  completed_arbitrage_count: number
  exit_active?: boolean
  exit_reason?: string
}

export interface ClassicGridPreviewPayload {
  symbol: string
  lower_price: number
  upper_price: number
  grid_count: number
  grid_mode: ClassicGridMode
  budget_usd: number
  slippage_limit_pct?: number
  initial_buy_enabled?: boolean
  trailing_up_enabled?: boolean
  trailing_up_cap_price?: number | null
  take_profit_price?: number | null
  current_price?: number
}

export interface ClassicGridPreviewResult {
  symbol: string
  lower_price: number
  upper_price: number
  grid_count: number
  grid_mode: ClassicGridMode
  reference_price: number
  grid_prices: number[]
  per_grid_shares: number
  per_grid_notional_usd: number
  buy_grid_count: number
  sell_grid_count: number
  initial_buy_shares: number
  initial_buy_cost_usd: number
  reserve_buy_cost_usd: number
  required_budget_usd: number
  min_profit_pct: number
  max_profit_pct: number
  available_cash_usd: number
  can_afford: boolean
  warnings: string[]
}

export type ClassicGridAiHorizon = 30 | 60 | 120

export interface ClassicGridAiRequest {
  symbol: string
  horizon_days?: ClassicGridAiHorizon
  budget_usd?: number
  initial_buy_enabled?: boolean
  slippage_limit_pct?: number
  current_price?: number
}

export interface ClassicGridAiResult {
  symbol: string
  horizon_days: ClassicGridAiHorizon
  reference_price: number
  lower_price: number
  upper_price: number
  grid_count: number
  grid_mode: ClassicGridMode
  atr_14: number
  atr_14_pct: number
  bollinger_lower: number
  bollinger_upper: number
  percentile_05_low: number
  percentile_95_high: number
  range_width_pct: number
  data_source: string
  bars_used: number
  fallback_used: boolean
  backtest_days: number
  backtest_arbitrage_count: number
  backtest_grid_profit_usd: number
  backtest_grid_apr_pct: number
  backtest_total_return_pct: number
  max_drawdown_pct: number
  in_range_days_pct: number
  suggested_stop_loss_price: number | null
  suggested_trailing_up_cap_price: number | null
  rationale: string
  disclaimer: string
  plan: ClassicGridPreviewResult
}

export interface ClassicGridCreatePayload extends ClassicGridPreviewPayload {
  name?: string
  trigger_price?: number | null
  take_profit_price?: number | null
  stop_loss_price?: number | null
  trailing_up_enabled?: boolean
  trailing_up_cap_price?: number | null
  idempotency_key?: string
}

export interface ClassicGridEditPayload {
  name?: string
  lower_price?: number
  upper_price?: number
  grid_count?: number
  grid_mode?: ClassicGridMode
  budget_usd?: number
  top_up_initial_buy?: boolean
  trigger_price?: number | null
  take_profit_price?: number | null
  stop_loss_price?: number | null
  slippage_limit_pct?: number
  trailing_up_enabled?: boolean
  trailing_up_cap_price?: number | null
  current_price?: number
  idempotency_key?: string
}

export interface ClassicGridEditPreviewResult {
  symbol: string
  is_structural: boolean
  will_immediately_activate?: boolean
  activate_buy_shares?: number
  activate_buy_cost_usd?: number
  reference_price: number
  old_lower_price?: number
  old_upper_price?: number
  old_grid_count?: number
  lower_price: number
  upper_price: number
  grid_count: number
  grid_mode: ClassicGridMode
  old_budget_usd: number
  new_budget_usd: number
  budget_delta_usd: number
  existing_cost_basis_usd: number
  existing_shares: number
  old_per_grid_shares: number
  new_per_grid_shares: number
  buy_grid_count: number
  sell_grid_count: number
  mapped_holding_grids: number
  overflow_shares: number
  top_up_shares: number
  top_up_cost_usd: number
  reserve_buy_cost_usd: number
  required_cash_usd: number
  required_total_budget_usd: number
  available_cash_usd: number
  own_open_buy_reserved_usd: number
  open_orders_to_cancel: number
  min_profit_pct: number
  max_profit_pct: number
  can_apply: boolean
  grid_prices: number[]
  warnings: string[]
}

export interface ClassicGridEditResult {
  applied: boolean
  pending_cancel: boolean
  pending_cancel_count?: number
  idempotent_replay?: boolean
  initial_order_unknown?: boolean
  unknown?: boolean
  message?: string
  bot: BotItem
  preview?: ClassicGridEditPreviewResult
}

export interface ExtractGridProfitResult {
  bot: BotItem
  pools: PoolAllocation
  extracted_amount_usd: number
  remaining_withdrawable_usd: number
  idempotent_replay: boolean
}

// Stage 2: TradingView-Style Chart Drawings
export type ChartDrawingTool =
  | 'cursor'
  | 'trendline'
  | 'hline'
  | 'hray'
  | 'channel'
  | 'fib'
  | 'rect'
  | 'measure'
  | 'text'

export interface ChartDrawingPoint {
  time: string
  price: number
}

export interface ChartDrawingItem {
  id: string
  type: Exclude<ChartDrawingTool, 'cursor'>
  points: ChartDrawingPoint[]
  color: string
  lineWidth: number
  dashed?: boolean
  text?: string
  locked?: boolean
}

// Stage 2: Pionex Pro Customizable Docking Split-Pane Workspace
export type TerminalPanelId = 'chart' | 'market_book' | 'trade_panel' | 'bottom_dock'
export type TerminalPresetId = 'standard' | 'big_chart' | 'focus_order'

export interface TerminalWorkspaceConfig {
  version: number
  preset: TerminalPresetId | 'custom'
  locked: boolean
  leftRatio: number         // top-left (chart + market_book) vs right trade_panel (0.52..0.85)
  chartRatio: number        // chart vs market_book within top-left (0.60..0.90)
  topHeightRatio: number    // top workspace height in px (360..760)
  visible: Record<TerminalPanelId, boolean>
  orderTop: ('chart' | 'market_book' | 'trade_panel')[]
  maximized: TerminalPanelId | null
}

export interface OrderBookLevel {
  price: number
  volume: number
  cum_volume: number
  diff_volume?: number
}

export interface OrderBookTrade {
  price: number
  volume: number
  tick_type: number // 1=outer/buy-initiated, 2=inner/sell-initiated, 0=neutral
  ts: string
}

export interface OrderBookSnapshot {
  symbol: string
  market: MarketType
  lot: 'common' | 'odd'
  tier?: 'live' | 'sim'
  live_subscribed: boolean
  depth_levels: number
  source: string
  stale?: boolean
  session?: string
  updated_at?: string
  bids: OrderBookLevel[]
  asks: OrderBookLevel[]
  total_bid_vol: number
  total_ask_vol: number
  bid_ratio_pct: number | null
  ask_ratio_pct: number | null
  spread: number | null
  spread_pct: number | null
  bid_side_total_vol: number | null
  ask_side_total_vol: number | null
  last_price: number | null
  change_pct: number | null
  trades: OrderBookTrade[]
}

