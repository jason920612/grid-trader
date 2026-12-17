// GridTrader route C - M4-C2 account operations (see account_ops.hpp).
#include "engine/account_ops.hpp"

#include "broker/paper_broker.hpp"
#include "engine/calculator.hpp"
#include "engine/cash_gate.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "storage/codec_settings.hpp"
#include "storage/settings_writer.hpp"

#include <set>

namespace gt::engine {
namespace {

constexpr const char* kResetRefused = "僅限紙上模擬（Paper）帳號可重置測試帳本；永豐模擬／實盤與 IBKR 帳號不可重置";
constexpr const char* kResetDone = "已清空模擬盤測試帳本與部位";
constexpr const char* kBoundBrokerType =
    "多帳號模式請使用頂部帳號切換器（/api/accounts/switch），不可直接覆寫已綁定帳號的券商類型";
constexpr const char* kProximityOrder =
    "拉遠自動撤單門檻 (proximity_withdraw_pct) 必須大於逼近預掛門檻 (proximity_stage_pct)";

const std::vector<Ratio> kSeedWeights{Ratio::from_units(25), Ratio::from_units(31), Ratio::from_units(44)};
const std::vector<Ratio> kSeedDrops{Ratio::from_units(0), Ratio::from_units(10), Ratio::from_units(20)};

Ratio merged_ratio(const Json& data, const char* key) {  // float(data[key])
    try {
        return Ratio::from_raw(storage::codec::number_to_raw(data.at(key), Ratio::kDecimals, {}, std::string("AppSettings.") + key));
    } catch (const storage::codec::CodecError& e) {
        throw EngineError(e.what());
    }
}

// The demo wide-grid bot shell (BotConfig(...) keyword arguments shared by both seeded bots).
storage::BotConfig seed_bot(const char* id, const char* name, const char* symbol, core::BotStatus status, Px ref_high) {
    storage::BotConfig b;
    b.id = id;
    b.name = name;
    b.symbol = symbol;
    b.strategy_type = storage::StrategyType::WideGrid;
    b.execution_mode = storage::ExecutionMode::FullAuto;
    b.anchor_mode = storage::AnchorMode::DeepDip;
    b.status = status;
    b.budget_usd = Money::from_units(19'272);
    b.tranche_weights = kSeedWeights;
    b.buy_drops_pct = kSeedDrops;
    b.tp1_pct = Ratio::from_units(18);
    b.tp2_pct = Ratio::from_units(30);
    b.trailing_stop_pct = Ratio::from_units(9);
    b.skim_ratio_pct = Ratio::from_units(70);
    b.reference_high = ref_high;
    return b;
}

calc::TranchePlanInput seed_plan(const feeds::Quote& q, Ratio fee_rate) {
    calc::TranchePlanInput in;
    in.budget = Money::from_units(19'272);
    in.tranche_weights = kSeedWeights;
    in.buy_drops_pct = kSeedDrops;
    in.anchor_mode = storage::AnchorMode::DeepDip;
    in.reference_high = q.high_52w;
    in.current_price = q.price;
    in.fee_rate = fee_rate;
    in.market = core::Market::US;
    return in;
}

}  // namespace

// ------------------------------------------------------------------------------------------------ paper reset
Json reset_paper_sandbox(EngineContext& ctx, feeds::MarketDataProvider* md) {
    if (!core::is_paper(ctx.broker().broker_type()) || !core::is_paper(ctx.account())) throw EngineError(kResetRefused);
    if (md != nullptr) md->clear_all_overrides();
    storage::reset_ledger(ctx.db(), ctx.now_iso());
    if (auto* paper = dynamic_cast<broker::PaperBroker*>(&ctx.broker())) paper->reset_sandbox();
    ctx.last_cash_report() = CashReport{};  // _last_reconciliation = _default_reconciliation()
    invalidate_live_balance_cache(ctx, true);
    ctx.cash_block() = CashBlockState{};
    ctx.touch();
    Json ev = Json::object();
    ev["reset"] = true;
    ctx.emit(make_event("refresh", std::move(ev)));
    Json out = Json::object();
    out["ok"] = true;
    out["message"] = kResetDone;
    return out;
}

// ------------------------------------------------------------------------------------------------- settings
ApplySettingsResult apply_settings(EngineContext& ctx, storage::DataStore& store, const Json& patch,
                                   bool confirm_live_switch, const std::optional<std::string>& pin_hash_override,
                                   bool clear_pin) {
    (void)confirm_live_switch;  // read only by validate_broker_mode_switch, unreachable for a bound account
    if (!patch.is_null() && !patch.is_object()) throw EngineError("settings patch must be a JSON object");
    const core::BrokerType account = ctx.account();
    const storage::AppSettings cur = store.settings_for(account);
    Json data = storage::codec::encode_settings(cur);  // cur.model_dump()
    Json safe = Json::object();
    if (patch.is_object()) {
        for (auto it = patch.begin(); it != patch.end(); ++it) {
            if (it.key() != "kill_switch") safe[it.key()] = it.value();
        }
    }
    if (const auto bt = safe.find("broker_type"); bt != safe.end()) {
        if (!bt->is_string() || bt->get_ref<const std::string&>() != core::to_string(cur.broker_type)) {
            throw EngineError(kBoundBrokerType);
        }
    }
    if (clear_pin) {
        safe["access_pin_hash"] = "";
        safe["access_pin"] = "";
    } else if (pin_hash_override) {
        safe["access_pin_hash"] = *pin_hash_override;
        safe["access_pin"] = "";
    }
    bool broker_changed = false;
    std::set<std::string> fields;
    for (auto it = safe.begin(); it != safe.end(); ++it) {
        const std::string& k = it.key();
        fields.insert(k);
        if (k.rfind("shioaji_", 0) == 0) {
            const auto old = data.find(k);  // getattr(cur, k, None)
            if (old == data.end() || *old != it.value()) broker_changed = true;
        }
    }
    for (auto it = safe.begin(); it != safe.end(); ++it) data[it.key()] = it.value();  // data.update(safe_patch)
    if (merged_ratio(data, "proximity_withdraw_pct") <= merged_ratio(data, "proximity_stage_pct")) {
        throw EngineError(kProximityOrder);
    }
    storage::AppSettings updated;
    try {
        updated = storage::codec::decode_settings(data);  // AppSettings.model_validate(data)
    } catch (const storage::codec::CodecError& e) {
        throw EngineError(e.what());
    }
    try {
        storage::save_settings(store, account, updated, fields, ctx.now_iso());
    } catch (const storage::SecretsDecryptError& e) {
        throw EngineError(e.what());  // main.py maps SecretsDecryptError to HTTP 400 with its message
    }
    if (cur.protect_active_bot_reserve && !updated.protect_active_bot_reserve) {
        notify_local_buy_reservation_released(ctx);
    }
    ctx.touch();
    ApplySettingsResult r;
    r.broker_changed = broker_changed;
    r.settings = store.settings_for(account);
    return r;
}

// ---------------------------------------------------------------------------------------------- demo seed
bool seed_initial_demo_data_if_empty(EngineContext& ctx) {
    const storage::AppSettings s = ctx.settings();
    if (s.broker_type != core::BrokerType::Paper || ctx.account() != core::BrokerType::Paper) return false;
    storage::LedgerDb& db = ctx.db();
    if (db.get_kv("demo_seeded_once") == "1") return false;  // P2-1: never after a seed or a sandbox reset
    if (!db.list_bots().empty() || !db.list_orders().empty()) {
        db.set_kv("demo_seeded_once", "1", ctx.now_iso());
        return false;
    }
    const Ratio fee_rate = calc::effective_buy_fee_rate(core::Market::US, s);  // fee_rate_pct / 100
    const feeds::Quote smh_q = ctx.broker().get_quote("SMH");
    const feeds::Quote grid_q = ctx.broker().get_quote("GRID");
    const std::string now = ctx.now_iso();

    // 1) SMH wide grid #1 with a pre-filled tranche 1
    calc::TranchePlanInput smh_in = seed_plan(smh_q, fee_rate);
    smh_in.t1_anchor_price = smh_q.price;
    std::vector<storage::TrancheState> smh_tranches = calc::compute_tranche_plan(smh_in);
    const Shares t1_shares = max_shares(smh_tranches.at(0).planned_shares, Shares::of(1));
    const Money t1_notional = notional_2dp(smh_q.price, t1_shares);
    const Money t1_fee = pct_of_2dp(t1_notional, s.fee_rate_pct);  // round(t1_notional * fee_rate, 2)
    smh_tranches[0].filled_shares = t1_shares;
    smh_tranches[0].fill_price = smh_q.price;
    smh_tranches[0].filled_at = now;
    smh_tranches[0].status = core::TrancheStatus::Filled;
    storage::BotConfig smh = seed_bot("bot-smh-01", "SMH 半導體寬網格 #1", "SMH", core::BotStatus::Holding, smh_q.high_52w);
    smh.t1_anchor_price = smh_q.price;
    smh.total_shares = t1_shares;
    smh.avg_cost = smh_q.price;
    smh.total_cost_basis = r2(t1_notional + t1_fee);
    smh.trailing_high_price = smh_q.price;
    smh.fees_paid_usd = t1_fee;
    smh.tranches = std::move(smh_tranches);
    smh.tp_tiers = calc::compute_tp_tiers({t1_shares, smh_q.price, Ratio::from_units(18), Ratio::from_units(30),
                                           Ratio::from_units(9), smh_q.price, false, nullptr, core::Market::US, ""});

    storage::OrderRecord o;
    o.id = "ord-seed-smh-1";
    o.broker_order_id = "PPR-SEED0001";
    o.broker_type = core::BrokerType::Paper;
    o.bot_id = smh.id;
    o.bot_name = smh.name;
    o.leg_type = storage::LegType::Tranche;
    o.leg_index = 1;
    o.symbol = "SMH";
    o.action = core::Action::Buy;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Day;
    o.quantity = t1_shares;
    o.filled_quantity = t1_shares;
    o.cum_filled_value_usd = t1_notional;
    o.booked_fee_usd = t1_fee;
    o.limit_price = smh_q.price;
    o.fill_price = smh_q.price;
    o.notional_usd = t1_notional;
    o.fee_usd = t1_fee;
    o.status = core::OrderStatus::Filled;
    o.note = "模擬盤示範建倉：第 1 批（25%）";
    o.created_at = now;
    o.updated_at = now;

    storage::OrderFill f;
    f.order_id = o.id;
    f.broker_order_id = o.broker_order_id;
    f.symbol = "SMH";
    f.action = "BUY";
    f.delta_qty = t1_shares;
    f.cum_filled_qty = t1_shares;
    f.fill_price = smh_q.price;
    f.notional_usd = t1_notional;
    f.fee_usd = t1_fee;
    f.created_at = now;

    // 2) GRID wide grid #2 monitoring (waiting for its T1 trigger)
    storage::BotConfig grid = seed_bot("bot-grid-02", "GRID 智慧電網寬網格 #2", "GRID", core::BotStatus::Monitoring, grid_q.high_52w);
    grid.tranches = calc::compute_tranche_plan(seed_plan(grid_q, fee_rate));
    grid.tp_tiers = calc::compute_tp_tiers({Shares{}, Px{}, Ratio::from_units(18), Ratio::from_units(30), Ratio::from_units(9),
                                            Px{}, false, nullptr, core::Market::US, ""});

    db.atomic([&] {
        db.save_bot(smh, now);
        db.save_order(o);
        if (!db.record_order_fill(f)) throw EngineError("示範建倉已有成交紀錄，未重複扣款。");
        storage::AccountPools pools = ctx.pools();
        pools.broker_cash_usd = r2(pools.broker_cash_usd - t1_notional - t1_fee);
        ctx.save_pools(pools);
        db.save_bot(grid, now);
        db.set_kv("demo_seeded_once", "1", now);
    });
    ctx.touch();
    return true;
}

}  // namespace gt::engine
