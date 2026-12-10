// GridTrader route C - M4-C2 manual-fill reversal (see reverse_fill.hpp).
#include "engine/reverse_fill.hpp"

#include "engine/bot_legs.hpp"
#include "engine/calculator.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_common.hpp"
#include "engine/position_protections.hpp"
#include "engine/reservations.hpp"
#include "storage/codec_bot.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"

#include <map>
#include <set>
#include <tuple>

namespace gt::engine {
namespace {

using core::OrderStatus;
using core::TierStatus;
using core::TrancheStatus;
using storage::LegType;

const Money kTol2 = Money::from_raw(200);  // 0.02
const Px kTolPx = Px::from_raw(100);       // 0.01

const char* const kIncomplete = "此委託快照資料不完整或無人工補登股數增量，無法安全自動沖銷";

const Json* field(const Json& obj, const char* key) {
    if (!obj.is_object()) return nullptr;
    const auto it = obj.find(key);
    return (it == obj.end() || it->is_null()) ? nullptr : &*it;
}

// float(obj.get(key) or 0.0) at D's precision
template <class D>
D num(const Json& obj, const char* key) {
    const Json* v = field(obj, key);
    return v == nullptr ? D{} : D::from_raw(storage::codec::number_to_raw(*v, D::kDecimals, {}, std::string("snapshot.") + key));
}
template <class D>
std::optional<D> opt_num(const Json& obj, const char* key) {
    const Json* v = field(obj, key);
    if (v == nullptr) return std::nullopt;
    return D::from_raw(storage::codec::number_to_raw(*v, D::kDecimals, {}, std::string("snapshot.") + key));
}
std::optional<std::int64_t> opt_int(const Json& obj, const char* key) {
    const Json* v = field(obj, key);
    if (v == nullptr || !v->is_number()) return std::nullopt;
    return storage::codec::number_to_raw(*v, 0, {}, std::string("snapshot.") + key);
}
std::optional<std::string> opt_str(const Json& obj, const char* key) {
    const Json* v = field(obj, key);
    return (v != nullptr && v->is_string()) ? std::optional<std::string>(v->get<std::string>()) : std::nullopt;
}
std::vector<Ratio> ratio_list(const Json& obj, const char* key) {
    std::vector<Ratio> out;
    const Json* v = field(obj, key);
    if (v == nullptr || !v->is_array()) return out;
    for (const auto& e : *v) out.push_back(Ratio::from_raw(storage::codec::number_to_raw(e, Ratio::kDecimals, {}, key)));
    return out;
}
bool present(const Json& snap, const char* key) {  // Python truthiness of a dict value
    const Json* v = field(snap, key);
    return v != nullptr && !(v->is_object() && v->empty());
}
template <class D>
bool far(D a, D b, D tol) {
    const D d = a < b ? b - a : a - b;
    return d >= tol;
}

using LegKey = std::tuple<std::int64_t, std::string, std::int64_t, std::optional<std::string>>;

std::vector<LegKey> post_legs(const Json& post_bot, const char* list, const char* idx) {
    std::vector<LegKey> out;
    const Json* v = field(post_bot, list);
    if (v == nullptr || !v->is_array()) return out;
    for (const auto& t : *v) {
        out.emplace_back(opt_int(t, idx).value_or(0), opt_str(t, "status").value_or(""), opt_int(t, "filled_shares").value_or(0),
                         opt_str(t, "staged_order_id"));
    }
    return out;
}

std::optional<storage::OrderRecord> find_order(EngineContext& ctx, const std::string& id) {
    auto o = ctx.db().get_order_by_id(id);
    return o ? o : ctx.db().get_order_by_broker_id(id);
}

std::size_t later_orders(EngineContext& ctx, const storage::OrderRecord& order, const std::string& owner_id, const std::string& marked_at,
                         const std::string* etf_symbol) {
    // V-03: SQL count eliminates the 200-row list_orders truncation blind spot.
    if (marked_at.empty()) return 0;
    const std::optional<std::string> bid = owner_id.empty() ? std::nullopt : std::optional<std::string>(owner_id);
    const std::string sym = etf_symbol != nullptr ? *etf_symbol : std::string();
    return static_cast<std::size_t>(std::max<std::int64_t>(
        ctx.db().count_later_orders(bid, sym, order.id, marked_at, etf_symbol != nullptr), 0));
}

// P1-1 / P2-2: restored staged ids of cancelled / terminal orders are released; needs_review ones stay locked.
void sanitize_legs(EngineContext& ctx, storage::BotConfig& bot, const std::set<std::string>& rev_ids) {
    for (auto& tr : bot.tranches) {
        const auto& sid = tr.staged_order_id;
        if (sid && !sid->empty() && rev_ids.count(*sid) != 0) {
            tr.status = TrancheStatus::Unknown;
            continue;
        }
        if (sid && !sid->empty()) {
            const auto linked = find_order(ctx, *sid);
            if (!linked || !etf::reserved_status(linked->status)) {
                tr.staged_order_id.reset();
                tr.staged_at.reset();
                if (tr.status == TrancheStatus::Staged || tr.status == TrancheStatus::Submitted || tr.status == TrancheStatus::CancelPending ||
                    tr.status == TrancheStatus::Unknown) {
                    const bool done = linked && linked->status == OrderStatus::Filled && tr.planned_shares.is_positive() &&
                                      tr.filled_shares >= tr.planned_shares;
                    tr.status = done ? TrancheStatus::Filled : TrancheStatus::Waiting;
                }
            } else if (linked->status == OrderStatus::CancelPending) {
                tr.status = TrancheStatus::CancelPending;
            } else if (linked->status == OrderStatus::Unknown || linked->status == OrderStatus::NeedsReview) {
                tr.status = TrancheStatus::Unknown;
            }
        } else if (tr.status == TrancheStatus::Staged || tr.status == TrancheStatus::Submitted || tr.status == TrancheStatus::CancelPending) {
            tr.status = TrancheStatus::Waiting;
        }
    }
    for (auto& tp : bot.tp_tiers) {
        const auto idle = [&] {
            return (tp.tier == 3 && bot.trailing_armed && tp.planned_shares > tp.filled_shares) ? TierStatus::Armed : TierStatus::Waiting;
        };
        const auto& sid = tp.staged_order_id;
        if (sid && !sid->empty() && rev_ids.count(*sid) != 0) {
            tp.status = TierStatus::Unknown;
            continue;
        }
        if (sid && !sid->empty()) {
            const auto linked = find_order(ctx, *sid);
            if (!linked || !etf::reserved_status(linked->status)) {
                tp.staged_order_id.reset();
                tp.staged_at.reset();
                if (tp.status == TierStatus::Staged || tp.status == TierStatus::Submitted || tp.status == TierStatus::CancelPending ||
                    tp.status == TierStatus::Unknown) {
                    tp.status = idle();
                }
            } else if (linked->status == OrderStatus::CancelPending) {
                tp.status = TierStatus::CancelPending;
            } else if (linked->status == OrderStatus::Unknown || linked->status == OrderStatus::NeedsReview) {
                tp.status = TierStatus::Unknown;
            }
        } else if (tp.status == TierStatus::Staged || tp.status == TierStatus::Submitted || tp.status == TierStatus::CancelPending) {
            tp.status = idle();
        }
    }
}

struct Deltas {
    std::int64_t qty{0};
    Money gross, fee, realized, skimmed, broker_cash, skimmed_pool, manual_pnl;
    Px manual_fp;
    std::string suffix;
    std::string now;
};

void reverse_etf(EngineContext& ctx, const storage::OrderRecord& order, const Json& snap, const Deltas& d) {
    auto etf = ctx.db().get_custom_etf(*order.bot_id);
    if (!etf) throw EngineError("對應自組 ETF 已不存在，無法自動沖銷");
    if (!present(snap, "pre_etf_json") || !present(snap, "post_etf_json")) {
        throw EngineError("缺少自組 ETF 補登快照，禁止自動沖銷，請人工核對持倉與帳本");
    }
    const std::string marked_at = opt_str(snap, "marked_at").value_or("");
    const std::string sym = etf::upper_strip(order.symbol);
    // V-03: fail closed on any non-terminal order, corrupt order/comp, or active compensation row for this ETF constituent.
    const auto res_safe = ctx.db().list_reserved_orders_safe();
    for (const auto& cr : res_safe.corrupt) {
        if (etf::upper_strip(cr.label) == sym) {
            throw EngineError("自組 ETF " + etf->ticker + " 成分股 " + sym + " 存在損毀之未結案委託（" + cr.id + "），禁止自動沖銷");
        }
    }
    for (const auto& o : res_safe.valid) {
        if (o.id == order.id) continue;
        if (o.bot_id.value_or("") == etf->id && o.leg_type == LegType::CustomEtf && etf::upper_strip(o.symbol) == sym &&
            !core::is_terminal(o.status)) {
            throw EngineError("自組 ETF " + etf->ticker + " 成分股 " + sym + " 尚有未結案委託（" + o.id + "），禁止自動沖銷");
        }
    }
    for (const char* st : {"queued", "processing", "resting_limit"}) {
        const auto cs = ctx.db().list_compensation_orders_safe(std::string(st));
        for (const auto& cr : cs.corrupt) {
            if (cr.label.empty() || etf::upper_strip(cr.label) == sym) {
                throw EngineError("自組 ETF " + etf->ticker + " 成分股 " + sym + " 存在損毀之補償單（" + cr.id + "），禁止自動沖銷");
            }
        }
        for (const auto& c : cs.valid) {
            if (c.source == storage::CompSource::CustomEtf && c.bot_id.value_or("") == etf->id && etf::upper_strip(c.symbol) == sym) {
                throw EngineError("自組 ETF " + etf->ticker + " 成分股 " + sym + " 尚有進行中之預約／補償委託（" + c.id + "），禁止自動沖銷");
            }
        }
    }
    const std::size_t later = later_orders(ctx, order, etf->id, marked_at, &sym);
    if (later > 0) {
        throw EngineError("自組 ETF " + etf->ticker + " 成分股 " + sym + " 在人工補登後已有 " + std::to_string(later) + " 筆後續委託，禁止自動沖銷");
    }
    const storage::CustomEtf pre_etf = storage::codec::decode_custom_etf(snap["pre_etf_json"]);
    const storage::CustomEtf post_etf = storage::codec::decode_custom_etf(snap["post_etf_json"]);
    storage::EtfConstituent* cur = etf::find_constituent(*etf, sym);
    const storage::EtfConstituent* post = etf::find_constituent(post_etf, sym);
    const storage::EtfConstituent* pre = etf::find_constituent(pre_etf, sym);
    if (cur == nullptr || post == nullptr || cur->shares != post->shares || far(cur->total_cost_basis, post->total_cost_basis, kTol2) ||
        far(cur->realized_pnl_usd, post->realized_pnl_usd, kTol2)) {
        throw EngineError("自組 ETF " + etf->ticker + " 成分股 " + sym + " 持倉與補登後快照不一致，禁止自動沖銷");
    }
    cur->shares = pre != nullptr ? pre->shares : Shares{};
    cur->avg_cost = pre != nullptr ? pre->avg_cost : Px{};
    cur->total_cost_basis = pre != nullptr ? pre->total_cost_basis : Money{};
    cur->realized_pnl_usd = pre != nullptr ? pre->realized_pnl_usd : Money{};
    cur->fees_paid_usd = pre != nullptr ? pre->fees_paid_usd : Money{};
    const Px cur_avg = cur->avg_cost;
    etf->realized_pnl_usd = r2(etf->realized_pnl_usd - d.realized);
    etf->fees_paid_usd = r2(max_money(etf->fees_paid_usd - d.fee, Money{}));
    ctx.db().save_custom_etf(*etf, d.now);
    if (order.action == core::Action::Sell) {
        storage::CashflowEntry e;
        e.id = new_id("cf-", 8);
        e.bot_id = etf->id;
        e.bot_name = etf::owner_name(*etf);
        e.symbol = sym;
        e.cycle_count = 1;
        e.tier_label = "自組ETF人工補登沖銷" + d.suffix;
        e.shares_sold = Shares::of(-d.qty);
        e.avg_cost = cur_avg;
        e.sell_price = d.manual_fp;
        e.gross_proceeds_usd = -d.gross;
        e.fee_usd = -d.fee;
        e.realized_profit_usd = -d.realized;
        e.profit_compounded_usd = -d.realized;
        e.created_at = d.now;
        ctx.db().save_ledger_entry(e);
    }
}

void reverse_bot(EngineContext& ctx, const storage::OrderRecord& order, const Json& snap, const Deltas& d) {
    auto bot = ctx.db().get_bot(*order.bot_id);
    if (!bot) throw EngineError("對應機器人已不存在，無法自動沖銷");
    if (!present(snap, "pre_bot_json") || !present(snap, "post_bot_json")) {
        throw EngineError("缺少機器人補登快照，禁止自動沖銷，請人工核對持倉與帳本");
    }
    const Json& pre_j = snap["pre_bot_json"];
    const Json& post_j = snap["post_bot_json"];
    // strict unchanged trading-state guard (no fragile incremental fallback) + V-03 in-flight / comp / constituent checks
    const std::string marked_at = opt_str(snap, "marked_at").value_or("");
    const auto res_safe = ctx.db().list_reserved_orders_safe();
    for (const auto& cr : res_safe.corrupt) {
        if (cr.label.empty() || etf::upper_strip(cr.label) == etf::upper_strip(order.symbol) ||
            etf::upper_strip(cr.label) == etf::upper_strip(bot->symbol)) {
            throw EngineError("機器人存在損毀之未結案委託紀錄（" + cr.id + "），禁止自動沖銷");
        }
    }
    for (const auto& o : res_safe.valid) {
        if (o.id != order.id && o.bot_id.value_or("") == bot->id && !core::is_terminal(o.status)) {
            throw EngineError("機器人目前尚有未結案委託（" + o.id + "），禁止自動沖銷以免超賣或帳本失真");
        }
    }
    for (const char* st : {"queued", "processing", "resting_limit"}) {
        const auto cs = ctx.db().list_compensation_orders_safe(std::string(st));
        if (!cs.corrupt.empty()) {
            throw EngineError("補償佇列存在損毀紀錄（" + cs.corrupt.front().id + "），禁止自動沖銷");
        }
        for (const auto& c : cs.valid) {
            if (c.bot_id.value_or("") == bot->id) {
                throw EngineError("機器人尚有進行中之預約／補償委託（" + c.id + "），禁止自動沖銷");
            }
        }
    }
    std::vector<std::string> diffs;
    if (const std::size_t later = later_orders(ctx, order, bot->id, marked_at, nullptr); later > 0) {
        diffs.push_back("已新增 " + std::to_string(later) + " 筆後續委託");
    }
    if (bot->custom_etf_id) {
        const storage::BotConfig post_b = storage::codec::decode_bot(post_j);
        bool const_diff = bot->etf_constituents.size() != post_b.etf_constituents.size();
        for (std::size_t i = 0; !const_diff && i < bot->etf_constituents.size(); ++i) {
            const auto& a = bot->etf_constituents[i];
            const auto& b = post_b.etf_constituents[i];
            if (etf::upper_strip(a.symbol) != etf::upper_strip(b.symbol) || a.shares != b.shares ||
                far(a.total_cost_basis, b.total_cost_basis, kTol2) || far(a.realized_pnl_usd, b.realized_pnl_usd, kTol2)) {
                const_diff = true;
            }
        }
        if (const_diff) diffs.emplace_back("ETF 成分股持倉已變更");
    }
    if (bot->strategy_type == storage::StrategyType::ClassicGrid) {
        const storage::BotConfig post_b = storage::codec::decode_bot(post_j);
        bool cg_diff = !bot->classic_grid.has_value() || !post_b.classic_grid.has_value();
        if (!cg_diff) {
            const auto& a = *bot->classic_grid;
            const auto& b = *post_b.classic_grid;
            cg_diff = far(a.realized_grid_profit_usd, b.realized_grid_profit_usd, kTol2) ||
                      far(a.extracted_profit_usd, b.extracted_profit_usd, kTol2) ||
                      a.completed_arbitrage_count != b.completed_arbitrage_count ||
                      a.initial_buy_done != b.initial_buy_done ||
                      a.exit_active != b.exit_active ||
                      far(a.lower_price, b.lower_price, kTolPx) ||
                      far(a.upper_price, b.upper_price, kTolPx) ||
                      a.grid_count != b.grid_count ||
                      a.grid_mode != b.grid_mode ||
                      a.per_grid_shares != b.per_grid_shares ||
                      a.levels.size() != b.levels.size();
            for (std::size_t i = 0; !cg_diff && i < a.levels.size(); ++i) {
                const auto& la = a.levels[i];
                const auto& lb = b.levels[i];
                if (la.holding_shares != lb.holding_shares || far(la.entry_price, lb.entry_price, kTolPx) ||
                    far(la.entry_fee_usd, lb.entry_fee_usd, kTol2) || la.completed_cycles != lb.completed_cycles ||
                    la.active_buy_order_id != lb.active_buy_order_id || la.active_sell_order_id != lb.active_sell_order_id) {
                    cg_diff = true;
                }
            }
        }
        if (cg_diff) diffs.emplace_back("普通網格格位持倉、套利統計或已提取利潤已異動");
    }
    if (opt_int(post_j, "cycle_count") != std::optional<std::int64_t>(bot->cycle_count)) diffs.emplace_back("輪次已變更");
    if (opt_int(post_j, "total_shares") != std::optional<std::int64_t>(bot->total_shares.count())) diffs.emplace_back("持股股數已變更");
    if (far(bot->total_cost_basis, num<Money>(post_j, "total_cost_basis"), kTol2)) diffs.emplace_back("持倉總成本已變更");
    if (far(bot->realized_profit_usd, num<Money>(post_j, "realized_profit_usd"), kTol2)) diffs.emplace_back("已實現損益已變更");
    if (far(bot->skimmed_profit_usd, num<Money>(post_j, "skimmed_profit_usd"), kTol2)) diffs.emplace_back("抽離利潤已變更");
    if (far(bot->fees_paid_usd, num<Money>(post_j, "fees_paid_usd"), kTol2)) diffs.emplace_back("累計手續費已變更");
    const bool rolled = opt_int(pre_j, "cycle_count").value_or(0) != opt_int(post_j, "cycle_count").value_or(0);
    const bool ref_changed = !rolled && far(bot->reference_high, num<Px>(post_j, "reference_high"), kTolPx);
    if (far(bot->budget_usd, num<Money>(post_j, "budget_usd"), kTol2) || bot->tranche_weights != ratio_list(post_j, "tranche_weights") ||
        bot->buy_drops_pct != ratio_list(post_j, "buy_drops_pct") ||
        opt_str(post_j, "anchor_mode") != std::optional<std::string>(std::string(storage::enum_name(bot->anchor_mode))) || ref_changed) {
        diffs.emplace_back("網格預算、錨點或買進批次設定已修改");
    }
    std::vector<LegKey> cur_tr, cur_tp;
    for (const auto& t : bot->tranches) {
        cur_tr.emplace_back(t.index, std::string(core::to_string(t.status)), t.filled_shares.count(), t.staged_order_id);
    }
    for (const auto& t : bot->tp_tiers) cur_tp.emplace_back(t.tier, std::string(core::to_string(t.status)), t.filled_shares.count(), t.staged_order_id);
    if (cur_tr != post_legs(post_j, "tranches", "index") || cur_tp != post_legs(post_j, "tp_tiers", "tier")) {
        diffs.emplace_back("批次或停利階層狀態已變動");
    }
    if (!diffs.empty()) {
        std::string all;
        for (std::size_t i = 0; i < diffs.size(); ++i) all += (i > 0 ? "、" : "") + diffs[i];
        throw EngineError("機器人在人工補登後已有後續異動（" + all + "），禁止自動沖銷，請人工核對持倉與帳本");
    }
    // P1-2: dynamic position / cycle / leg state + the system-mutated rollover anchors; user config edits are kept
    const storage::BotConfig pre = storage::codec::decode_bot(pre_j);
    bot->cycle_count = pre.cycle_count;
    bot->anchor_mode = pre.anchor_mode;
    bot->reference_high = pre.reference_high;
    bot->buy_drops_pct = pre.buy_drops_pct;
    bot->t1_anchor_price = pre.t1_anchor_price;
    bot->total_shares = pre.total_shares;
    bot->avg_cost = pre.avg_cost;
    bot->total_cost_basis = pre.total_cost_basis;
    bot->trailing_high_price = pre.trailing_high_price;
    bot->trailing_armed = pre.trailing_armed;
    bot->realized_profit_usd = pre.realized_profit_usd;
    bot->skimmed_profit_usd = pre.skimmed_profit_usd;
    bot->fees_paid_usd = pre.fees_paid_usd;
    if (opt_int(post_j, "consecutive_rejects").value_or(0) == bot->consecutive_rejects &&
        opt_str(post_j, "reject_backoff_until") == bot->reject_backoff_until &&
        (field(post_j, "last_reject_reason") == nullptr ? std::optional<std::string>("") : opt_str(post_j, "last_reject_reason")) ==
            std::optional<std::string>(bot->last_reject_reason)) {
        bot->consecutive_rejects = pre.consecutive_rejects;
        bot->reject_backoff_until = pre.reject_backoff_until;
        bot->last_reject_reason = pre.last_reject_reason;
    }
    bot->tranches = pre.tranches;
    bot->tp_tiers = pre.tp_tiers;
    if (bot->strategy_type == storage::StrategyType::ClassicGrid && pre.classic_grid) {
        // P2-03: preserve live risk / control settings (TP, SL, trailing_up, trigger) edited after manual fill!
        const auto live_cg = bot->classic_grid;
        bot->classic_grid = pre.classic_grid;
        if (live_cg) {
            bot->classic_grid->take_profit_price = live_cg->take_profit_price;
            bot->classic_grid->stop_loss_price = live_cg->stop_loss_price;
            bot->classic_grid->trailing_up_enabled = live_cg->trailing_up_enabled;
            bot->classic_grid->trailing_up_cap_price = live_cg->trailing_up_cap_price;
            if (!bot->classic_grid->trigger_activated) {
                bot->classic_grid->trigger_price = live_cg->trigger_price;
                bot->classic_grid->trigger_direction_down = live_cg->trigger_direction_down;
            }
        }
    }
    if (bot->custom_etf_id) {
        // holdings come back from the snapshot; target weights stay whatever the ETF says today
        std::map<std::string, Ratio> live_w;
        for (const auto& c : bot->etf_constituents) live_w[c.symbol] = c.target_weight_pct;
        bot->etf_constituents = pre.etf_constituents;
        for (auto& c : bot->etf_constituents) {
            const auto it = live_w.find(c.symbol);
            c.target_weight_pct = it == live_w.end() ? Ratio{} : it->second;
        }
    }
    std::set<std::string> rev_ids{order.id};
    if (!order.broker_order_id.empty()) rev_ids.insert(order.broker_order_id);
    sanitize_legs(ctx, *bot, rev_ids);
    if (bot->strategy_type == storage::StrategyType::ClassicGrid && bot->classic_grid) {
        auto clear_stale = [&](std::optional<std::string>& ref) {
            if (!ref || ref->empty()) return;
            if (rev_ids.count(*ref) != 0) { ref.reset(); return; }
            const auto o = ctx.db().get_order_by_id(*ref);
            if (!o || core::is_terminal(o->status)) ref.reset();
        };
        for (auto& lv : bot->classic_grid->levels) {
            clear_stale(lv.active_buy_order_id);
            clear_stale(lv.active_sell_order_id);
        }
    }
    if (bot->custom_etf_id) {
        etf::rebuild_etf_tiers(*bot);
    } else if (bot->strategy_type == storage::StrategyType::WideGrid &&
               (bot->tp1_pct != pre.tp1_pct || bot->tp2_pct != pre.tp2_pct || bot->trailing_stop_pct != pre.trailing_stop_pct)) {
        const std::vector<storage::TakeProfitTierState> existing = bot->tp_tiers;
        calc::TpTierInput in{bot->total_shares, bot->avg_cost, bot->tp1_pct, bot->tp2_pct, bot->trailing_stop_pct, bot->trailing_high_price,
                             bot->trailing_armed, bot->total_shares.is_positive() ? &existing : nullptr, ctx.market(), bot->symbol};
        bot->tp_tiers = calc::compute_tp_tiers(in);
    }
    // P2-1: always derived from the LIVE is_paused (never re-pauses a resumed bot)
    bot->status = bot->is_paused ? core::BotStatus::Paused : derive_active_bot_status(*bot);
    bot->updated_at = d.now;
    ctx.db().save_bot(*bot, d.now);
    if (order.action == core::Action::Sell) {
        storage::CashflowEntry e;
        e.id = new_id("cf-", 8);
        e.bot_id = bot->id;
        e.bot_name = bot->name;
        e.symbol = bot->custom_etf_id ? etf::upper_strip(order.symbol) : bot->symbol;
        e.cycle_count = (order.cycle_count && *order.cycle_count != 0) ? *order.cycle_count : bot->cycle_count;
        e.tier_label = "人工補登沖銷" + d.suffix;
        e.shares_sold = Shares::of(-d.qty);
        Px leg_avg = bot->avg_cost;
        if (bot->custom_etf_id) {
            for (const auto& c : bot->etf_constituents) {
                if (etf::upper_strip(c.symbol) == e.symbol) { leg_avg = c.avg_cost; break; }
            }
        }
        e.avg_cost = leg_avg;
        e.sell_price = d.manual_fp;
        e.gross_proceeds_usd = -d.gross;
        e.fee_usd = -d.fee;
        e.realized_profit_usd = -d.realized;
        e.profit_skimmed_usd = -d.skimmed;
        e.profit_compounded_usd = -r2(d.realized - d.skimmed);
        e.created_at = d.now;
        ctx.db().save_ledger_entry(e);
    }
}

void reverse_manual_position(EngineContext& ctx, const storage::OrderRecord& order, const Json& snap, const Deltas& d) {
    // V-P1-04: enforce later_orders, in-flight manual orders, open comps, triggered protections, and sell reservation guard.
    const std::string sym = etf::upper_strip(order.symbol);
    const std::string marked_at = opt_str(snap, "marked_at").value_or("");
    auto check_manual_ord = [&](const storage::OrderRecord& o) {
        if (o.id == order.id) return;
        if (o.leg_type != LegType::Spot && o.bot_id.has_value()) return;
        if (etf::upper_strip(o.symbol) != sym) return;
        if (!core::is_terminal(o.status)) {
            throw EngineError("手動現股 " + sym + " 目前尚有未結案委託（" + o.id + "），禁止自動沖銷以免超賣或帳本失真");
        }
        if (!marked_at.empty() && o.created_at >= marked_at) {
            throw EngineError("手動現股 " + sym + " 在人工補登後已有後續委託（" + o.id + "），禁止自動沖銷");
        }
    };
    const auto res_safe = ctx.db().list_reserved_orders_safe();
    for (const auto& cr : res_safe.corrupt) {
        if (etf::upper_strip(cr.label) == sym) {
            throw EngineError("手動現股 " + sym + " 存在損毀之未結案委託紀錄（" + cr.id + "），禁止自動沖銷");
        }
    }
    for (const auto& o : res_safe.valid) check_manual_ord(o);
    if (!marked_at.empty() && ctx.db().count_later_orders(std::nullopt, sym, order.id, marked_at, false) > 0) {
        throw EngineError("手動現股 " + sym + " 在人工補登後已有後續委託，禁止自動沖銷");
    }
    for (const char* st : {"queued", "processing", "resting_limit"}) {
        const auto cs = ctx.db().list_compensation_orders_safe(std::string(st));
        for (const auto& cr : cs.corrupt) {
            if (cr.label.empty() || etf::upper_strip(cr.label) == sym) {
                throw EngineError("手動現股 " + sym + " 存在損毀之補償委託（" + cr.id + "），禁止自動沖銷");
            }
        }
        for (const auto& c : cs.valid) {
            if (c.source == storage::CompSource::Spot && etf::upper_strip(c.symbol) == sym) {
                throw EngineError("手動現股 " + sym + " 尚有進行中之預約／補償委託（" + c.id + "），禁止自動沖銷");
            }
        }
    }
    if (const auto plan = get_position_protection(ctx, sym)) {
        for (const auto& r : plan->rules) {
            if (r.status == ProtectionStatus::Triggered) {
                throw EngineError("手動現股 " + sym + " 尚有已觸發中之止盈止損規則（" + r.id + "），禁止自動沖銷");
            }
        }
    }
    const auto pos = ctx.db().get_manual_position(order.symbol);
    const Json* pre_j = field(snap, "pre_manual_pos_json");
    const Json* post_j = field(snap, "post_manual_pos_json");
    const Px pre_avg = num<Px>(snap, "pre_manual_avg_cost");
    const Shares restored_sh = pre_j == nullptr ? Shares{} : Shares::of(opt_int(*pre_j, "shares").value_or(0));
    if (restored_sh < reserved_manual_sell_shares(ctx, order.symbol)) {
        throw EngineError("手動現股 " + sym + " 沖銷後股數低於現行在途賣單圈存股數，禁止自動沖銷");
    }
    const bool matches = (!pos && post_j == nullptr) ||
                         (pos && post_j != nullptr && opt_int(*post_j, "shares") == std::optional<std::int64_t>(pos->shares.count()) &&
                          !far(pos->total_cost_basis, num<Money>(*post_j, "total_cost_basis"), kTol2) &&
                          !far(pos->realized_pnl_usd, num<Money>(*post_j, "realized_pnl_usd"), kTol2));
    if (!matches) throw EngineError("手動現股持倉在人工補登後已有後續成交異動，禁止自動沖銷，請人工核對庫存與帳本");
    if (pre_j == nullptr) {
        ctx.db().delete_manual_position(order.symbol);
    } else {
        storage::ManualPosition restored = storage::codec::decode_manual_position(*pre_j);
        restored.updated_at = d.now;
        ctx.db().save_manual_position(restored, d.now);
    }
    if (order.action == core::Action::Sell) {  // P2-2 / P1-3: the exact isolated negative realized-PnL row
        storage::ManualRealizedPnl e;
        e.id = new_id("mpnl-", 8);
        e.order_id = order.id;
        e.symbol = order.symbol;
        e.shares_sold = Shares::of(-d.qty);
        e.avg_cost = pre_avg.is_positive() ? pre_avg : d.manual_fp;
        e.sell_price = d.manual_fp;
        e.gross_proceeds_usd = -d.gross;
        e.fee_usd = -d.fee;
        e.realized_pnl_usd = -d.manual_pnl;
        e.created_at = d.now;
        ctx.db().save_manual_realized_pnl(e);
    }
}

}  // namespace

Json reverse_manual_fill(EngineContext& ctx, const std::string& order_id, const std::string& note) {
    auto found = find_order(ctx, order_id);
    if (!found) throw EngineError("找不到該筆委託單");
    storage::OrderRecord order = std::move(*found);
    if (order.manual_fill_reversed) throw EngineError("此筆人工補登成交已執行過沖銷，不可重複沖銷");
    if (!order.manually_filled) throw EngineError("此委託並非人工補登成交，禁止執行人工沖銷");
    if (!order.manual_fill_snapshot_json || order.manual_fill_snapshot_json->empty()) {
        throw EngineError("缺少補登前快照資料，無法安全自動沖銷，請人工核對帳本");
    }
    Json snap;
    try {
        snap = storage::codec::parse_json(*order.manual_fill_snapshot_json);
    } catch (const std::exception&) {
        throw EngineError(kIncomplete);
    }
    const Json* pre_order = field(snap, "pre_order");
    const Json* post_order = field(snap, "post_order");
    Deltas d;
    d.qty = opt_int(snap, "delta_qty").value_or(0);
    if (pre_order == nullptr || !pre_order->is_object() || d.qty <= 0 || post_order == nullptr || !post_order->is_object() || post_order->empty()) {
        throw EngineError(kIncomplete);
    }
    // P1-1: any later broker fill or price correction of THIS order blocks the reversal
    if (opt_int(*post_order, "filled_quantity") != std::optional<std::int64_t>(order.filled_quantity.count()) ||
        far(order.cum_filled_value_usd, num<Money>(*post_order, "cum_filled_value_usd"), kTol2) ||
        far(order.booked_fee_usd, num<Money>(*post_order, "booked_fee_usd"), kTol2) ||
        far(order.booked_realized_profit_usd, num<Money>(*post_order, "booked_realized_profit_usd"), kTol2) ||
        far(order.booked_skimmed_profit_usd, num<Money>(*post_order, "booked_skimmed_profit_usd"), kTol2)) {
        throw EngineError("此委託在人工補登後已有券商後續成交或均價校正，禁止自動沖銷，請核對券商明細與庫存");
    }
    d.gross = r2(num<Money>(snap, "delta_gross_usd"));
    d.fee = r2(num<Money>(snap, "delta_fee_usd"));
    d.realized = r2(num<Money>(snap, "delta_realized_profit_usd"));
    d.skimmed = r2(num<Money>(snap, "delta_skimmed_profit_usd"));
    d.broker_cash = r2(num<Money>(snap, "delta_broker_cash_usd"));
    d.skimmed_pool = r2(num<Money>(snap, "delta_skimmed_pool_usd"));
    d.manual_pnl = r2(num<Money>(snap, "delta_manual_realized_pnl_usd"));
    const Px snap_fp = num<Px>(snap, "manual_fill_price");
    d.manual_fp = snap_fp.is_positive() ? snap_fp
                                        : ((order.fill_price && !order.fill_price->is_zero()) ? *order.fill_price : order.limit_price);
    d.suffix = note.empty() ? "" : "：" + note;
    d.now = ctx.now_iso();

    storage::AccountPools saved_pools;
    ctx.db().atomic([&] {
        storage::AccountPools pools = ctx.pools();
        // broker cash + skim pool stay conserved: a skim already withdrawn is taken back from broker cash
        if (d.skimmed_pool.is_positive()) {
            const Money deduct = r2(core::min_of(pools.skimmed_cash_pool_usd, d.skimmed_pool));
            const Money shortfall = r2(d.skimmed_pool - deduct);
            pools.skimmed_cash_pool_usd = r2(pools.skimmed_cash_pool_usd - deduct);
            pools.broker_cash_usd = r2(pools.broker_cash_usd - d.broker_cash - shortfall);
        } else {
            pools.skimmed_cash_pool_usd = r2(pools.skimmed_cash_pool_usd - d.skimmed_pool);
            pools.broker_cash_usd = r2(pools.broker_cash_usd - d.broker_cash);
        }
        if (order.leg_type == LegType::CustomEtf && order.bot_id) {
            reverse_etf(ctx, order, snap, d);
        } else if (order.bot_id && order.leg_type != LegType::Spot) {
            reverse_bot(ctx, order, snap, d);
        } else {
            reverse_manual_position(ctx, order, snap, d);
        }
        // fill rows above the pre-fill quantity go, the cumulative fields come back: a re-entry or a later broker sync
        // settles cleanly
        const Shares pre_filled = Shares::of(opt_int(*pre_order, "filled_quantity").value_or(0));
        ctx.db().delete_order_fills_above(order.id, pre_filled);
        const auto pre_fp = opt_num<Px>(*pre_order, "fill_price");
        const Money pre_notional = num<Money>(*pre_order, "notional_usd");
        const Money pre_booked_fee = num<Money>(*pre_order, "booked_fee_usd");
        const bool pre_tent = snap.contains("pre_tentative_fill_price") && snap["pre_tentative_fill_price"].is_boolean() &&
                              snap["pre_tentative_fill_price"].get<bool>();
        if (pre_tent && pre_filled.is_positive()) {
            // V-P1-04: restore pre-existing order_fills rows & tentative flag reverted from combined MarkFilled correction.
            const Px restore_px = (pre_fp && pre_fp->is_positive()) ? *pre_fp : order.limit_price;
            ctx.db().adjust_order_fills_for_price_correction(order.id, restore_px, pre_notional, pre_booked_fee);
            order.tentative_fill_price = true;
        }
        order.filled_quantity = pre_filled;
        order.cum_filled_value_usd = num<Money>(*pre_order, "cum_filled_value_usd");
        order.booked_fee_usd = pre_booked_fee;
        order.booked_realized_profit_usd = num<Money>(*pre_order, "booked_realized_profit_usd");
        order.booked_skimmed_profit_usd = num<Money>(*pre_order, "booked_skimmed_profit_usd");
        order.fill_price = pre_fp;
        order.notional_usd = pre_notional;
        order.fee_usd = num<Money>(*pre_order, "fee_usd");
        order.manually_filled = false;
        order.manual_fill_reversed = true;
        order.manual_fill_snapshot_json.reset();
        order.last_fractional_qty = opt_num<Ratio>(*pre_order, "last_fractional_qty");
        order.acknowledged_fractional_qty = opt_num<Ratio>(*pre_order, "acknowledged_fractional_qty");
        set_status(order, OrderStatus::NeedsReview);
        order.updated_at = d.now;
        order.note += " | 已執行人工補登沖銷(-" + std::to_string(d.qty) + "股)" + d.suffix;
        ctx.db().save_order(order);
        saved_pools = ctx.save_pools(pools);
        if (order.etf_basket_id && order.bot_id) etf::refresh_etf_bot(ctx, *order.bot_id);
    });
    ctx.touch();
    if (order.leg_type == LegType::Spot || !order.bot_id) (void)reconcile_position_protections(ctx, order.symbol);
    ctx.emit(make_event("order_resolved", order_json(order)));
    Json result = Json::object();
    result["ok"] = true;
    result["order"] = order_json(order);
    result["pools"] = pools_json(saved_pools);
    return result;
}

}  // namespace gt::engine
