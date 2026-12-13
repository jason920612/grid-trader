// GridTrader route C - M4-B Taiwan corporate-action guard (see corp_action_check.hpp).
#include "engine/corp_action_check.hpp"

#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/bot_rules.hpp"
#include "engine/cash_gate.hpp"
#include "engine/classic_grid.hpp"
#include "engine/position_protections_internal.hpp"
#include "market/tick_size.hpp"

#include <map>
#include <set>

namespace gt::engine {
namespace {

constexpr core::CivilTime kCloseRecordFrom{13, 35, 0, 0};
constexpr core::CivilTime kCloseAcceptAnyFrom{14, 30, 0, 0};
constexpr const char* kCorpUnknownKv = "corp_action_unknown_handled";
constexpr const char* kCorpScaledKv = "corp_action_scaled";

std::set<std::string> load_day_set(EngineContext& ctx, const char* kv, const std::string& today) {
    std::set<std::string> out;
    const auto raw = ctx.db().get_kv(kv);
    if (!raw) return out;
    const Json j = Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || !j.is_object() || j.value("date", std::string()) != today || !j.contains("symbols") || !j["symbols"].is_array()) {
        return out;
    }
    for (const auto& s : j["symbols"]) {
        if (s.is_string()) out.insert(s.get<std::string>());
    }
    return out;
}

void save_day_set(EngineContext& ctx, const char* kv, const std::string& today, const std::set<std::string>& symbols) {
    Json j{{"date", today}, {"symbols", Json::array()}};
    for (const auto& s : symbols) j["symbols"].push_back(s);
    ctx.db().set_kv(kv, j.dump(), ctx.now_iso());
}

struct DayState {
    std::string today;
    std::set<std::string> done, unknown, scaled;
};

// P2-15: called INSIDE a scaling transaction - the scaled pairs (+ the symbol's checked marker) land with the bots or not
// at all.  `st` itself is updated by the caller after the commit.
void persist_scaling(EngineContext& ctx, const DayState& st, const std::vector<std::string>& pairs, const std::string& done_sym) {
    auto scaled = st.scaled;
    scaled.insert(pairs.begin(), pairs.end());
    save_day_set(ctx, kCorpScaledKv, st.today, scaled);
    if (done_sym.empty()) return;
    auto done = st.done;
    done.insert(done_sym);
    save_day_set(ctx, kCorpCheckedKv, st.today, done);
}

// M5-Fix P1-D: the broker's daily K-bar close of EXACTLY `prev_d` (the last bar before today; a bar of any other date is
// refused).  Raw exchange closes: the Yahoo parser reads `indicators.quote.close` (split- but never dividend-adjusted;
// `adjclose` is never parsed); synthetic / unavailable series are refused.
std::optional<Px> kbar_close(EngineContext& ctx, const std::string& sym, const std::string& prev_d) {
    feeds::KbarsResult r;
    try {
        r = ctx.broker().get_kbars_with_source(sym, 10, false, false, {});
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (r.source == feeds::KbarSource::Simulated || r.source == feeds::KbarSource::Unavailable) return std::nullopt;
    for (auto it = r.bars.rbegin(); it != r.bars.rend(); ++it) {
        const std::string d = it->time.substr(0, 10);
        if (d > prev_d) continue;  // today's bar
        if (d != prev_d || !it->close.is_positive()) return std::nullopt;
        return r2(it->close);
    }
    return std::nullopt;
}

using CloseMemo = std::map<std::string, std::optional<Px>>;

// The previous trading day's close: the 13:35 record, else (M5-Fix P1-D) that day's K-bar; memoised per check.
std::optional<Px> previous_close(EngineContext& ctx, const std::string& sym, const std::string& prev_d, CloseMemo& memo) {
    if (const auto it = memo.find(sym); it != memo.end()) return it->second;
    std::optional<Px> c = recorded_tw_close(ctx, sym, prev_d);
    if (!c) c = kbar_close(ctx, sym, prev_d);
    memo[sym] = c;
    return c;
}

bool is_overnight_tw(const std::string& created_iso, const core::CivilDate& today_tw) {
    const auto ms = core::parse_iso8601_utc_ms(created_iso, core::NaiveTz::Utc);
    if (!ms) return true;  // missing / unparseable created_at -> Fail-Closed (overnight)
    const auto tw = core::to_taipei(*ms).local;
    return tw.date < today_tw || (tw.date == today_tw && tw.time < core::CivilTime{9, 0, 0, 0});
}

struct CorpOwners {
    std::map<std::string, std::vector<std::string>> plain;
    std::map<std::string, std::vector<std::string>> etf;
    std::set<std::string> prot;       // P1-12: symbols with active/pending manual position protections
    std::set<std::string> overnight;  // P1-2: symbols with overnight (< today 09:00 TPE) owners needing daily verify
    [[nodiscard]] std::set<std::string> symbols() const {
        std::set<std::string> out;
        for (const auto& [s, ids] : plain) out.insert(s);
        for (const auto& [s, ids] : etf) out.insert(s);
        for (const auto& s : prot) out.insert(s);
        return out;
    }
};

CorpOwners corp_action_owners(EngineContext& ctx, const std::optional<core::CivilDate>& today_tw = std::nullopt) {
    CorpOwners out;
    for (const auto& b : ctx.db().list_bots_safe().valid) {
        const bool ov = !today_tw || is_overnight_tw(b.created_at, *today_tw);
        if (!b.custom_etf_id) {
            out.plain[b.symbol].push_back(b.id);
            if (ov) out.overnight.insert(b.symbol);
            continue;
        }
        std::set<std::string> syms;
        for (const auto& c : b.etf_constituents) {
            if (c.shares.is_positive()) syms.insert(c.symbol);
        }
        try {
            if (const auto def = ctx.db().get_custom_etf(*b.custom_etf_id)) {
                for (const auto& c : def->constituents) syms.insert(c.symbol);
            }
        } catch (const std::exception&) {
        }
        for (const auto& s : syms) {
            out.etf[s].push_back(b.id);
            if (ov) out.overnight.insert(s);
        }
    }
    for (const auto& plan : list_position_protections(ctx)) {
        bool any_owned = false, any_ov = false;
        for (const auto& r : plan.rules) {
            const bool owned = r.status == ProtectionStatus::Active ||
                               (r.status == ProtectionStatus::Triggered && r.linked_comp_id && !r.linked_comp_id->empty());
            if (!owned) continue;
            any_owned = true;
            if (!today_tw || is_overnight_tw(r.created_at, *today_tw)) any_ov = true;
        }
        if (any_owned) out.prot.insert(plan.symbol);
        if (any_ov) out.overnight.insert(plan.symbol);
    }
    return out;
}

struct EtfAct {
    core::CorpActionKind kind{core::CorpActionKind::Unknown};
    Px reference;
    Px close;
};
using EtfActs = std::map<std::string, EtfAct>;  // constituent -> today's action

std::string fmt_ratio4(Ratio r) { return core::format_scaled_fixed(r.raw(), Ratio::kDecimals, 4, core::Round::HalfEven); }

Px scaled(Px p, Px reference, Px close, const std::string& sym, core::Round dir) {
    return market::round_tw_price(mul_px(p, reference.raw(), close.raw(), dir), sym, dir);
}

std::string ratio4(Px reference, Px close) {
    const std::int64_t v = core::mul_div_or_throw(reference.raw(), 10'000, close.raw(), core::Round::HalfEven);
    return core::format_scaled_fixed(v, 4, 4, core::Round::HalfEven);
}

Json ratio6_json(Px reference, Px close) {
    const std::int64_t v = core::mul_div_or_throw(reference.raw(), 1'000'000, close.raw(), core::Round::HalfEven);
    return storage::codec::raw_to_json(v, 6);
}

Json bot_payload(const storage::BotConfig& bot, Px reference, Px close) {
    Json p = Json::object();
    p["bot_id"] = bot.id;
    p["bot_name"] = bot.name;
    p["symbol"] = bot.symbol;
    p["ratio"] = ratio6_json(reference, close);
    return p;
}

bool close_quote_is_final(const feeds::Quote& q, const std::string& today, const core::CivilDateTime& now_tw) {
    if (now_tw.time >= kCloseAcceptAnyFrom) return true;
    if (q.ts_utc_ms <= 0) return true;  // no usable timestamp: the 13:35 wall-clock rule alone applies
    const auto ts = core::to_taipei(q.ts_utc_ms).local;
    const std::string d = core::to_iso(ts.date);
    if (d != today) return d > today;
    return ts.time >= core::CivilTime{13, 30, 0, 0};
}

// _etf_nav_ratio: the synthetic NAV is linear (NAV ~ sum w_i p_i / base_i), so with yesterday's closes a pure cash
// dividend moves it by exactly sum(w_i ref_i / base_i) / sum(w_i close_i / base_i).  nullopt when any input is missing.
std::optional<Ratio> etf_nav_ratio(EngineContext& ctx, const storage::BotConfig& bot, const EtfActs& acts, const std::string& prev_d,
                                   CloseMemo& memo) {
    std::optional<storage::CustomEtf> def;
    try {
        def = ctx.db().get_custom_etf(bot.custom_etf_id.value_or(""));
    } catch (const std::exception&) {
        def.reset();
    }
    if (!def || def->constituents.empty()) return std::nullopt;
    std::int64_t num = 0, den = 0;
    for (const auto& c : def->constituents) {
        const auto bp = def->base_prices.find(c.symbol);
        const Px base = bp == def->base_prices.end() ? Px{} : bp->second;
        const auto close = previous_close(ctx, c.symbol, prev_d, memo);  // M5-Fix P1-D: K-bar fallback too
        if (!base.is_positive() || !close) return std::nullopt;
        const auto a = acts.find(c.symbol);
        const Px today = a == acts.end() ? *close : a->second.reference;  // close x (reference / close)
        num = core::checked_add(num, core::mul_div_or_throw(c.target_weight_pct.raw(), today.raw(), base.raw(), core::Round::HalfEven));
        den = core::checked_add(den, core::mul_div_or_throw(c.target_weight_pct.raw(), close->raw(), base.raw(), core::Round::HalfEven));
    }
    if (den <= 0) return std::nullopt;
    return Ratio::from_raw(core::mul_div_or_throw(num, Ratio::kScale, den, core::Round::HalfEven));
}

// _apply_etf_bot_ex_dividend: NAV-denominated lines (unfired buy triggers, reference / trailing high, T1 anchor, the
// Tier 3 line) x the NAV ratio at cents; the cost basis and the NAV-scale avg cost alignment are untouched.  M5-Fix
// P2-15: scales + saves only - the caller commits it with its markers, then touches and emits the returned event.
EngineEvent scale_etf_bot_for_ex_dividend(EngineContext& ctx, const std::string& bot_id, Ratio nav_ratio, const std::string& desc) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    const auto sc = [&](Px p) {
        if (!p.is_positive()) return p;
        const std::int64_t cents = core::mul_div_or_throw(p.raw(), nav_ratio.raw(), core::checked_mul(Ratio::kScale, 100), core::Round::HalfEven);
        return Px::from_raw(core::checked_mul(cents, 100));
    };
    for (auto& tr : bot->tranches) {
        if (tr.status == core::TrancheStatus::Waiting && !tr.etf_fired_date) tr.trigger_price = sc(tr.trigger_price);
    }
    if (bot->t1_anchor_price) bot->t1_anchor_price = sc(*bot->t1_anchor_price);
    bot->reference_high = sc(bot->reference_high);
    bot->trailing_high_price = sc(bot->trailing_high_price);
    if (bot->tp_tiers.size() >= 3 && bot->tp_tiers[2].target_price) bot->tp_tiers[2].target_price = sc(*bot->tp_tiers[2].target_price);
    ctx.db().save_bot(*bot, ctx.now_iso());
    Json p{{"bot_id", bot->id}, {"bot_name", bot->name}, {"symbol", bot->symbol},
           {"ratio", storage::codec::raw_to_json(core::mul_div_or_throw(nav_ratio.raw(), 1'000'000, Ratio::kScale, core::Round::HalfEven), 6)},
           {"reason", "自組 ETF 機器人 " + bot->name + " 成分股 " + desc + " 今日除息：合成淨值係數 " + fmt_ratio4(nav_ratio) +
                      "，已將未觸發買點、移動停利高點與錨點等比換算，帳務成本不變"}};
    return make_event("ex_dividend_adjusted", std::move(p));
}

EngineEvent etf_unknown_buy_pause(EngineContext& ctx, const std::string& bot_id, const std::string& desc, bool cash_only) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    const std::string note = cash_only ? "成分股 " + desc + " 今日除息，但無法精算合成淨值調整係數"
                                       : "成分股 " + desc + " 參考價異動未列於除權息預告（或預告暫時無法取得）";
    if (!bot->buy_paused) *bot = halt_bot_buys(ctx, bot_id, note + "，暫停買進待確認");
    bot->buy_pause_reason = "corporate_action"; bot->corporate_action_note = note;
    ctx.db().save_bot(*bot, ctx.now_iso());
    notify_local_buy_reservation_released(ctx);
    if (bot->total_shares.is_positive()) set_bot_corp_action_exit_freeze(ctx, *bot);  // V-P1-07
    ctx.touch();
    Json p{{"bot_id", bot->id}, {"bot_name", bot->name}, {"symbol", bot->symbol},
           {"reason", "自組 ETF 機器人 " + bot->name + "：" + note +
                      (bot->total_shares.is_positive()
                           ? "，已暫停買進並暫時凍結第 3 段移動停利「已武裝 → 出場中」觸發（避免未換算缺口誤觸停損；TP1／TP2 與已出場單照常），請確認後再恢復買進"
                           : "，已暫停買進，請確認後再恢復買進")}};
    EngineEvent ev = make_event("corporate_action_buy_paused", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

// _handle_etf_bot_corporate_actions: any share-count change -> pause the whole bot; any unannounced change -> buy
// pause; only pure cash dividends -> scale the NAV lines by the basket's exact NAV ratio (else a buy pause).
EngineEvent handle_etf_bot_corporate_actions(EngineContext& ctx, DayState& st, const std::string& bot_id, const EtfActs& acts,
                                             const std::string& prev_d, CloseMemo& memo) {
    std::string desc;
    bool rights = false, unknown = false;
    const EtfAct* widest = nullptr;
    for (const auto& [sym, a] : acts) {
        if (!desc.empty()) desc += "、";
        desc += sym + "（參考價 NT$" + fmt2(a.reference) + "／前收 NT$" + fmt2(a.close) + "）";
        switch (a.kind) {
            case core::CorpActionKind::Rights: rights = true; break;
            case core::CorpActionKind::Unknown: unknown = true; break;
            case core::CorpActionKind::CashDividend: break;
        }
        // the biggest move |reference / close - 1| (first one wins a tie, like Python max())
        const auto move = [](const EtfAct& x) { return x.reference > x.close ? x.reference - x.close : x.close - x.reference; };
        if (widest == nullptr || core::checked_mul(move(a).raw(), widest->close.raw()) > core::checked_mul(move(*widest).raw(), a.close.raw())) {
            widest = &a;
        }
    }
    if (rights && widest != nullptr) return pause_for_corporate_action(ctx, bot_id, widest->reference, widest->close, "成分股 " + desc);
    if (unknown) return etf_unknown_buy_pause(ctx, bot_id, desc, false);
    const auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    const auto nav_ratio = etf_nav_ratio(ctx, *bot, acts, prev_d, memo);
    if (!nav_ratio) return etf_unknown_buy_pause(ctx, bot_id, desc, true);
    // M5-Fix P2-15: the NAV scaling and its "scaled today" markers commit together (no broker I/O inside)
    std::vector<std::string> pairs;
    for (const auto& [sym, a] : acts) pairs.push_back(bot_id + "|" + sym);
    std::optional<EngineEvent> ev;
    ctx.db().atomic([&] {
        ev = scale_etf_bot_for_ex_dividend(ctx, bot_id, *nav_ratio, desc);
        persist_scaling(ctx, st, pairs, {});
    });
    st.scaled.insert(pairs.begin(), pairs.end());
    clear_bot_corp_action_exit_freeze(ctx, *bot);  // V-P1-07: NAV lines scaled -> lift this bot's exit freeze only
    ctx.touch();
    ctx.emit_and_notify(*ev);
    return *ev;
}

EngineEvent scale_for_ex_dividend(EngineContext& ctx, storage::BotConfig& bot, Px reference, Px close) {
    const std::string& sym = bot.symbol;
    const auto nearest = core::Round::HalfUp;
    const bool cg_collapsed = (bot.strategy_type == storage::StrategyType::ClassicGrid && bot.classic_grid) &&
                              !scale_classic_grid_for_ex_dividend(ctx, bot, reference, close);
    for (auto& tr : bot.tranches) {
        if (tr.status != core::TrancheStatus::Filled && tr.trigger_price.is_positive()) tr.trigger_price = scaled(tr.trigger_price, reference, close, sym, core::Round::Floor);
        if (tr.immediate_anchor_price && tr.immediate_anchor_price->is_positive()) tr.immediate_anchor_price = scaled(*tr.immediate_anchor_price, reference, close, sym, nearest);
    }
    if (bot.t1_anchor_price && bot.t1_anchor_price->is_positive()) bot.t1_anchor_price = scaled(*bot.t1_anchor_price, reference, close, sym, nearest);
    if (bot.reference_high.is_positive()) bot.reference_high = scaled(bot.reference_high, reference, close, sym, nearest);
    if (bot.trailing_high_price.is_positive()) bot.trailing_high_price = scaled(bot.trailing_high_price, reference, close, sym, nearest);
    if (bot.avg_cost.is_positive()) bot.avg_cost = mul_px(bot.avg_cost, reference.raw(), close.raw(), core::Round::HalfEven);
    for (auto& t : bot.tp_tiers) {
        if (t.target_price && t.target_price->is_positive()) t.target_price = scaled(*t.target_price, reference, close, sym, t.tier == 3 ? core::Round::Floor : core::Round::Ceil);
    }
    ctx.db().save_bot(bot, ctx.now_iso());
    Json p = bot_payload(bot, reference, close);
    p["prev_close"] = px_json(close);
    p["reference"] = px_json(reference);
    p["reason"] = cg_collapsed
                      ? (sym + " 今日除息等比換算後普通網格相鄰價位重疊，已自動暫停機器人，請人工檢視區間後重啟")
                      : (sym + " 今日除息：參考價 NT$" + fmt2(reference) + "／前收 NT$" + fmt2(close) + "（係數 " + ratio4(reference, close) +
                         "），已將買點、停利、移動停利高點、網格線與錨點等比換算並對齊台股檔位，帳務成本不變");
    return make_event("ex_dividend_adjusted", std::move(p));
}

// M5-Fix P1-D: an unexplained gap on a held symbol - the Tier-3 Armed -> Exiting edge of its bots is frozen for today
// (an unscaled trailing high would read an ex-dividend open as a stop-loss and sell) + one warning per holding bot.
void freeze_tier3_exits(EngineContext& ctx, const std::vector<std::string>& ids, const std::string& sym, Px ref, Px close,
                        std::vector<EngineEvent>& events) {
    std::vector<storage::BotConfig> held;
    for (const auto& id : ids) {
        auto b = ctx.db().get_bot(id);
        if (b && b->total_shares.is_positive()) held.push_back(std::move(*b));
    }
    if (held.empty()) return;
    for (const auto& b : held) {
        set_bot_corp_action_exit_freeze(ctx, b);
        Json p = bot_payload(b, ref, close);
        p["reason"] = sym + " 今日參考價 NT$" + fmt2(ref) + "／前收 NT$" + fmt2(close) + "（係數 " + ratio4(ref, close) +
                      "）無法確認為除息（除權息預告未列或暫時無法取得），移動停利高點尚未等比換算：今日暫停第 3 段移動停利「已武裝 → 出場中」"
                      "的觸發，避免開盤缺口被誤判為停損而賣出（已在出場中的部位與 TP1／TP2 停利照常，買進同步暫停）；請確認價位後恢復買進即解除";
        EngineEvent ev = make_event("corporate_action_paused", std::move(p));
        ctx.emit_and_notify(ev);
        events.push_back(std::move(ev));
    }
}

void handle_prot_owner(EngineContext& ctx, DayState& st, const std::string& sym, core::CorpActionKind kind,
                       Px ref, Px close, bool mark_done, std::vector<EngineEvent>& events) {
    const std::string pkey = "pprot|" + sym;
    if (kind == core::CorpActionKind::CashDividend) {
        if (st.scaled.count(pkey) != 0) return;
        auto plan = get_position_protection(ctx, sym);
        if (!plan) return;
        bool mutated = false;
        const std::string now = ctx.now_iso();
        for (auto& r : plan->rules) {
            if (r.status != ProtectionStatus::Active) continue;
            if (r.trigger_price.is_positive()) {
                r.trigger_price = scaled(r.trigger_price, ref, close, sym, is_tp_side(r.kind) ? core::Round::Ceil : core::Round::Floor);
                mutated = true;
            }
            if (r.activation_price.is_positive()) {
                r.activation_price = scaled(r.activation_price, ref, close, sym, core::Round::HalfUp);
                mutated = true;
            }
            if (r.high_water_mark.is_positive()) {
                r.high_water_mark = scaled(r.high_water_mark, ref, close, sym, core::Round::HalfUp);
                mutated = true;
            }
            if (mutated) r.updated_at = now;
        }
        ctx.db().atomic([&] {
            if (mutated) pprot_detail::save_plan_now(ctx, *plan, true);
            persist_scaling(ctx, st, {pkey}, mark_done ? sym : std::string{});
        });
        st.scaled.insert(pkey);
        if (mark_done) st.done.insert(sym);
        clear_corp_action_exit_freeze(ctx, prot_exit_freeze_key(sym));  // V-P1-08: confirmed pure cash dividend -> lift prot freeze
        if (mutated) {
            ctx.touch();
            Json p = Json::object();
            p["symbol"] = sym;
            p["prev_close"] = px_json(close);
            p["reference"] = px_json(ref);
            p["reason"] = sym + " 今日除息：參考價 NT$" + fmt2(ref) + "／前收 NT$" + fmt2(close) + "（係數 " + ratio4(ref, close) +
                          "），已將手動持倉止盈／止損／移動停利觸發價等比換算並對齊台股檔位";
            EngineEvent ev = make_event("ex_dividend_adjusted", std::move(p));
            ctx.emit_and_notify(ev);
            events.push_back(std::move(ev));
        }
        return;
    }
    if (st.unknown.count(sym) != 0 && kind == core::CorpActionKind::Unknown) return;
    set_corp_action_exit_freeze(ctx, prot_exit_freeze_key(sym));  // V-P1-08: owner-scoped manual protection freeze
    Json p = Json::object();
    p["symbol"] = sym;
    p["prev_close"] = px_json(close);
    p["reference"] = px_json(ref);
    p["reason"] = sym + " 今日參考價 NT$" + fmt2(ref) + "／前收 NT$" + fmt2(close) + "（係數 " + ratio4(ref, close) +
                  "）涉及除權／減資或無法確認為純除息：今日已暫停手動持倉止盈／止損自動觸發以防開盤缺口誤清倉，請檢視價位後調整保護規則";
    EngineEvent ev = make_event("corporate_action_paused", std::move(p));
    ctx.emit_and_notify(ev);
    events.push_back(std::move(ev));
}

// One symbol's plain (single-symbol) bots.  `mark_done`: the verdict is final and nobody else owns the symbol.
void handle_plain_owners(EngineContext& ctx, DayState& st, const std::vector<std::string>& ids, const std::string& sym, core::CorpActionKind kind,
                         Px ref, Px close, bool mark_done, std::vector<EngineEvent>& events) {
    switch (kind) {
        case core::CorpActionKind::CashDividend: {
            cancel_classic_grid_orders_for_ex_div(ctx, ids);
            std::vector<EngineEvent> evs;
            std::vector<std::string> pairs;
            ctx.db().atomic([&] {
                evs.clear();
                pairs.clear();
                for (const auto& id : ids) {
                    if (st.scaled.count(id + "|" + sym) != 0) continue;  // an earlier, partly failed check scaled it
                    auto bot = ctx.db().get_bot(id);
                    if (!bot) continue;
                    evs.push_back(scale_for_ex_dividend(ctx, *bot, ref, close));
                    pairs.push_back(id + "|" + sym);
                }
                persist_scaling(ctx, st, pairs, mark_done ? sym : std::string());
            });
            st.scaled.insert(pairs.begin(), pairs.end());
            if (mark_done) st.done.insert(sym);
            ctx.touch();
            for (auto& ev : evs) {
                ctx.emit_and_notify(ev);
                events.push_back(std::move(ev));
            }
            for (const auto& id : ids) {
                if (const auto b = ctx.db().get_bot(id)) clear_bot_corp_action_exit_freeze(ctx, *b);
            }
            clear_corp_action_exit_freeze(ctx, sym);  // M5-Fix P1-D + V-P1-07: all bots on symbol scaled
            return;
        }
        case core::CorpActionKind::Rights:
            for (const auto& id : ids) {
                if (ctx.db().get_bot(id)) events.push_back(pause_for_corporate_action(ctx, id, ref, close));
            }
            return;
        case core::CorpActionKind::Unknown:
            if (st.unknown.count(sym) != 0) return;  // M5-Fix P1-D: handled by an earlier check today
            for (const auto& id : ids) {
                if (ctx.db().get_bot(id)) events.push_back(buy_pause_for_unknown_corporate_action(ctx, id, ref, close));
            }
            freeze_tier3_exits(ctx, ids, sym, ref, close, events);
            return;
    }
}

// M5-Fix P1-D: a freeze only ever covers its own day - older keys are dropped by the first checks of a new day.
void drop_stale_exit_freezes(EngineContext& ctx, const std::string& today) {
    try {
        for (const char* pfx : {kCorpExitFreezeKvPrefix, "corp_action_exit_lifted:", "corp_action_pending_verify:"}) {
            for (const auto& [key, value] : ctx.db().list_kv_prefix(pfx)) {
                if (value != today) ctx.db().delete_kv(key);
            }
        }
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Warn, "corp_action_exit_freeze_cleanup_failed", {{"error", std::string(e.what())}});
    }
}

std::string bare_freeze_symbol(const std::string& key) {
    const std::string u = core::text::ascii_upper(key);
    if (u.rfind("PPROT:", 0) == 0) return u.substr(6);
    if (u.rfind("ETF:", 0) == 0) return u.substr(4);
    if (u.rfind("BOT:", 0) == 0) return {};
    return u;
}

std::string legacy_bot_freeze_key(const storage::BotConfig& bot) {
    return bot.custom_etf_id ? etf_exit_freeze_key(bot.symbol) : bot.symbol;
}

}  // namespace

void clear_corp_action_exit_freeze(EngineContext& ctx, const std::string& symbol) {
    if (ctx.market() != core::Market::TW || symbol.empty()) return;
    try {
        if (ctx.db().delete_kv(std::string(kCorpExitFreezeKvPrefix) + core::text::ascii_upper(symbol))) ctx.touch();
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "corp_action_exit_freeze_clear_failed", {{"symbol", symbol}, {"error", std::string(e.what())}});
    }
}

void set_corp_action_exit_freeze(EngineContext& ctx, const std::string& symbol) {
    if (ctx.market() != core::Market::TW || symbol.empty()) return;
    ctx.db().set_kv(std::string(kCorpExitFreezeKvPrefix) + core::text::ascii_upper(symbol), core::to_iso(core::to_taipei(ctx.now_ms()).local.date),
                    ctx.now_iso());
    ctx.touch();
}

bool corp_action_unverified_today(EngineContext& ctx, const std::string& symbol) {
    if (ctx.market() != core::Market::TW || symbol.empty()) return false;
    try {
        const auto v = ctx.db().get_kv("corp_action_pending_verify:" + core::text::ascii_upper(symbol));
        return v && *v == core::to_iso(core::to_taipei(ctx.now_ms()).local.date);
    } catch (const std::exception&) {
        return true;  // P1-2: Fail-Closed on DB read error
    }
}

bool corp_action_exit_frozen(EngineContext& ctx, const std::string& symbol) {
    if (ctx.market() != core::Market::TW || symbol.empty()) return false;
    const std::string today = core::to_iso(core::to_taipei(ctx.now_ms()).local.date);
    try {
        const auto v = ctx.db().get_kv(std::string(kCorpExitFreezeKvPrefix) + core::text::ascii_upper(symbol));
        if (v && *v == today) return true;
        const std::string bare = bare_freeze_symbol(symbol);
        if (!bare.empty()) {
            const auto pv = ctx.db().get_kv("corp_action_pending_verify:" + bare);
            if (pv && *pv == today) return true;
        }
        return false;
    } catch (const std::exception& e) {
        log_event(core::LogLevel::Error, "corp_action_exit_freeze_read_failed", {{"symbol", symbol}, {"error", std::string(e.what())}});
        return true;  // P1-2: Fail-Closed on DB read error!
    }
}

void set_bot_corp_action_exit_freeze(EngineContext& ctx, const storage::BotConfig& bot) {
    if (ctx.market() != core::Market::TW) return;
    try {
        (void)ctx.db().delete_kv("corp_action_exit_lifted:" + core::text::ascii_upper(bot.id));
    } catch (const std::exception&) {
    }
    set_corp_action_exit_freeze(ctx, bot_exit_freeze_key(bot.id));
    set_corp_action_exit_freeze(ctx, legacy_bot_freeze_key(bot));
}

void clear_bot_corp_action_exit_freeze(EngineContext& ctx, const storage::BotConfig& bot) {
    if (ctx.market() != core::Market::TW) return;
    clear_corp_action_exit_freeze(ctx, bot_exit_freeze_key(bot.id));
    const std::string today = core::to_iso(core::to_taipei(ctx.now_ms()).local.date);
    try {
        ctx.db().set_kv("corp_action_exit_lifted:" + core::text::ascii_upper(bot.id), today, ctx.now_iso());
    } catch (const std::exception&) {
    }
    // V-P1-07: keep legacy symbol key set if any sibling bot of the same type/symbol is still frozen today!
    bool sibling_frozen = false;
    try {
        for (const auto& other : ctx.db().list_bots_safe().valid) {
            if (other.id == bot.id || other.symbol != bot.symbol) continue;
            if (other.custom_etf_id.has_value() != bot.custom_etf_id.has_value()) continue;
            if (corp_action_exit_frozen(ctx, bot_exit_freeze_key(other.id)) ||
                (other.buy_paused && other.buy_pause_reason.value_or("") == "corporate_action")) {
                sibling_frozen = true;
                break;
            }
        }
    } catch (const std::exception&) {
        sibling_frozen = true;
    }
    if (!sibling_frozen) clear_corp_action_exit_freeze(ctx, legacy_bot_freeze_key(bot));
}

bool is_bot_corp_action_exit_frozen(EngineContext& ctx, const storage::BotConfig& bot) {
    if (ctx.market() != core::Market::TW) return false;
    if (corp_action_exit_frozen(ctx, bot_exit_freeze_key(bot.id))) return true;
    try {
        const auto lifted = ctx.db().get_kv("corp_action_exit_lifted:" + core::text::ascii_upper(bot.id));
        if (lifted && *lifted == core::to_iso(core::to_taipei(ctx.now_ms()).local.date)) return false;
    } catch (const std::exception&) {
    }
    if (bot.custom_etf_id) {
        for (const auto& c : bot.etf_constituents) {
            if (c.shares.is_positive() && corp_action_unverified_today(ctx, c.symbol)) return true;
        }
    }
    return corp_action_exit_frozen(ctx, legacy_bot_freeze_key(bot));
}

void record_tw_closes(EngineContext& ctx, const market::MarketSessionInfo& session) {
    if (ctx.market() != core::Market::TW || session.session != core::SessionCode::AfterHours) return;
    const std::string today = session.et_date_str;
    const auto td = core::parse_iso_date(today);
    if (!td || !ctx.calendar()->is_trading_day(*td)) return;
    const auto now_tw = core::to_taipei(ctx.now_ms()).local;
    if (core::to_iso(now_tw.date) == today && now_tw.time < kCloseRecordFrom) return;
    auto& rec = ctx.runtime().tw_close_recorded;
    for (const auto& sym : corp_action_owners(ctx).symbols()) {
        const auto q = safe_quote(ctx, sym);
        if (!q || q->is_override || !quote_usable_for_valuation(ctx, *q) || !close_quote_is_final(*q, today, now_tw)) continue;
        const Px close = r2(q->price);
        const auto prev = rec.find(sym);
        if (prev != rec.end() && prev->second.first == today && prev->second.second == close) continue;
        Json j = Json::object();
        j["date"] = today;
        j["close"] = px_json(close);
        try {
            ctx.db().set_kv("tw_close:" + sym, j.dump(), ctx.now_iso());
            rec[sym] = {today, close};
        } catch (const std::exception& e) {
            log_event(core::LogLevel::Error, "tw_close_record_failed", {{"symbol", sym}, {"error", std::string(e.what())}});
        }
    }
}

std::optional<Px> recorded_tw_close(EngineContext& ctx, const std::string& symbol, const std::string& date_iso) {
    try {
        const auto raw = ctx.db().get_kv("tw_close:" + symbol);
        if (!raw) return std::nullopt;
        const Json j = Json::parse(*raw, nullptr, false);
        if (j.is_discarded() || !j.is_object() || j.value("date", std::string()) != date_iso || !j.contains("close")) return std::nullopt;
        const Px close = Px::from_raw(storage::codec::number_to_raw(j["close"], Px::kDecimals, {}, "tw_close"));
        return close.is_positive() ? std::optional<Px>(close) : std::nullopt;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

const std::optional<market::ExRightsSchedule>& ex_rights_schedule(EngineContext& ctx, const std::string& today_iso) {
    auto& c = ctx.runtime().ex_rights;
    const std::int64_t now_m = ctx.mono_ms();
    const bool stale_fail = !c.data && (!c.fail_mono_ms || now_m - *c.fail_mono_ms >= 600'000);
    if (!c.fetched || c.date != today_iso || stale_fail) {
        try {
            c.data = ctx.runtime().ex_rights_fetcher ? ctx.runtime().ex_rights_fetcher() : std::nullopt;
        } catch (const std::exception&) {
            c.data.reset();
        }
        c.fetched = true;
        c.date = today_iso;
        c.fail_mono_ms = c.data ? std::nullopt : std::optional<std::int64_t>(now_m);  // a failure is retried after 10 min
    }
    return c.data;
}

core::CorpActionKind effective_corporate_action_kind(core::CorpActionKind kind, Px reference, Px close) {
    // no distribution RAISES the reference; no plausible cash dividend cuts it by more than 20 %
    if (reference > close) return core::CorpActionKind::Rights;
    const bool deep_cut = core::checked_mul(reference.raw(), 100) < core::checked_mul(close.raw(), 80);
    if (kind == core::CorpActionKind::Unknown && deep_cut) return core::CorpActionKind::Rights;
    return kind;
}

std::vector<EngineEvent> check_tw_corporate_actions(EngineContext& ctx) {
    std::vector<EngineEvent> events;
    if (ctx.market() != core::Market::TW) return events;
    const auto now_tw = core::to_taipei(ctx.now_ms()).local;
    const auto cal = ctx.calendar();
    if (!cal->is_trading_day(now_tw.date) || now_tw.time < core::CivilTime{8, 0, 0, 0} || now_tw.time >= core::CivilTime{13, 30, 0, 0}) {
        return events;
    }
    DayState st;
    st.today = core::to_iso(now_tw.date);
    st.done = load_day_set(ctx, kCorpCheckedKv, st.today);
    st.unknown = load_day_set(ctx, kCorpUnknownKv, st.today);
    st.scaled = load_day_set(ctx, kCorpScaledKv, st.today);
    if (st.done.empty()) drop_stale_exit_freezes(ctx, st.today);
    const std::string prev_d = core::to_iso(cal->prev_trading_day(now_tw.date));
    const CorpOwners owners = corp_action_owners(ctx, now_tw.date);
    CloseMemo memo;
    std::set<std::string> newly_done, unknown_now, failed, etf_final;
    std::vector<std::string> etf_order;
    std::map<std::string, EtfActs> etf_actions;
    for (const auto& sym : owners.symbols()) {
        if (st.done.count(sym) != 0) continue;
        try {
            Px ref;
            try { ref = ctx.broker().get_reference_price(sym).value_or(Px{}); } catch (const std::exception&) { ref = Px{}; }
            const auto close = ref.is_positive() ? previous_close(ctx, sym, prev_d, memo) : std::nullopt;
            if (!ref.is_positive() || !close) {
                // P1-2: missing ref/prev_close on overnight live/sim TW owners fails CLOSED until verified!
                if (!ctx.profile().paper && !ctx.db().read_only() && owners.overnight.count(sym) != 0) {
                    try { ctx.db().set_kv("corp_action_pending_verify:" + core::text::ascii_upper(sym), st.today, ctx.now_iso()); } catch (const std::exception&) {}
                }
                continue;
            }
            if (!ctx.db().read_only()) {
                try { (void)ctx.db().delete_kv("corp_action_pending_verify:" + core::text::ascii_upper(sym)); } catch (const std::exception&) {}
            }
            const Px diff = ref > *close ? ref - *close : *close - ref;
            if (diff <= market::tw_tick_size(*close, market::is_tw_etf(sym))) {  // a normal day
                newly_done.insert(sym);
                continue;
            }
            const auto& schedule = ex_rights_schedule(ctx, st.today);
            const auto kind = effective_corporate_action_kind(market::classify_corporate_action(sym, st.today, schedule), ref, *close);
            // M5-Fix P1-D: an "unknown" read off a FAILED schedule fetch is retried (not marked checked) until it answers
            const bool final = kind != core::CorpActionKind::Unknown || schedule.has_value();
            const auto etf_it = owners.etf.find(sym);
            const bool etf_owned = etf_it != owners.etf.end();
            const bool prot_owned = owners.prot.count(sym) != 0;
            if (kind == core::CorpActionKind::Unknown) unknown_now.insert(sym);
            if (const auto it = owners.plain.find(sym); it != owners.plain.end()) {
                handle_plain_owners(ctx, st, it->second, sym, kind, ref, *close, final && !etf_owned && !prot_owned, events);
            }
            if (prot_owned) {
                handle_prot_owner(ctx, st, sym, kind, ref, *close, final && !etf_owned, events);
            }
            if (etf_owned) {
                for (const auto& id : etf_it->second) {
                    if (etf_actions.count(id) == 0) etf_order.push_back(id);
                    etf_actions[id][sym] = EtfAct{kind, ref, *close};
                }
                if (final) etf_final.insert(sym);
            } else if (final && kind != core::CorpActionKind::CashDividend) {
                newly_done.insert(sym);  // a cash dividend is marked inside its scaling transaction
            }
        } catch (const std::exception& e) {
            failed.insert(sym);
            log_event(core::LogLevel::Error, "corporate_action_check_failed", {{"symbol", sym}, {"error", std::string(e.what())}});
        }
    }
    for (const auto& id : etf_order) {
        try {
            if (!ctx.db().get_bot(id)) continue;
            EtfActs acts;
            for (const auto& [sym, a] : etf_actions[id]) {
                if (st.scaled.count(id + "|" + sym) != 0) continue;  // M5-Fix P2-15: already in this bot's NAV lines today
                if (a.kind == core::CorpActionKind::Unknown && st.unknown.count(sym) != 0) continue;  // P1-D: handled earlier today
                acts[sym] = a;
            }
            if (!acts.empty()) events.push_back(handle_etf_bot_corporate_actions(ctx, st, id, acts, prev_d, memo));
        } catch (const std::exception& e) {
            for (const auto& [sym, a] : etf_actions[id]) failed.insert(sym);
            log_event(core::LogLevel::Error, "corporate_action_etf_bot_failed", {{"bot_id", id}, {"error", std::string(e.what())}});
        }
    }
    for (const auto& sym : etf_final) {
        if (failed.count(sym) == 0) newly_done.insert(sym);
    }
    std::set<std::string> unknown_all = st.unknown;
    for (const auto& sym : unknown_now) {
        if (failed.count(sym) == 0) unknown_all.insert(sym);
    }
    if (unknown_all != st.unknown) save_day_set(ctx, kCorpUnknownKv, st.today, unknown_all);
    const std::size_t before = st.done.size();
    st.done.insert(newly_done.begin(), newly_done.end());
    if (st.done.size() != before) save_day_set(ctx, kCorpCheckedKv, st.today, st.done);
    return events;
}

EngineEvent apply_ex_dividend(EngineContext& ctx, storage::BotConfig& bot, Px reference, Px close) {
    EngineEvent ev = scale_for_ex_dividend(ctx, bot, reference, close);
    ctx.touch();
    ctx.emit_and_notify(ev);
    return ev;
}

EngineEvent pause_for_corporate_action(EngineContext& ctx, const std::string& bot_id, Px reference, Px close, const std::string& subject) {
    pause_bot_resources(ctx, bot_id, "偵測到除權／股數變動，暫停機器人待使用者確認");
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    const std::string why = reference <= close ? "除權（股票股利／增資）" : "參考價高於前收（減資／合股）";
    const std::string what =
        subject.empty() ? bot->symbol + " 今日參考價 NT$" + fmt2(reference) + " 與前收 NT$" + fmt2(close) + " 不符" : subject;
    const std::string note = what + "（係數 " + ratio4(reference, close) + "，" + why + "）";
    bot->is_paused = true;
    bot_transition(*bot, core::BotStatus::Paused);
    bot->pause_reason = "corporate_action";
    bot->auto_resume_at.reset(); bot->corporate_action_note = note;
    ctx.db().save_bot(*bot, ctx.now_iso());
    notify_local_buy_reservation_released(ctx);
    ctx.touch();
    Json p = bot_payload(*bot, reference, close);
    p["reason"] = note + "，涉及股數變動，已暫停機器人並撤銷掛單；請確認庫存與價位後再手動恢復";
    EngineEvent ev = make_event("corporate_action_paused", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

EngineEvent buy_pause_for_unknown_corporate_action(EngineContext& ctx, const std::string& bot_id, Px reference, Px close) {
    auto bot = ctx.db().get_bot(bot_id);
    if (!bot) throw EngineError("找不到機器人");
    const std::string note = bot->symbol + " 今日參考價 NT$" + fmt2(reference) + " 與前收 NT$" + fmt2(close) + " 不符（係數 " + ratio4(reference, close) +
                             "），未列於除權息預告（或預告暫時無法取得）";
    if (!bot->buy_paused) *bot = halt_bot_buys(ctx, bot_id, note + "，暫停買進待確認");
    bot->buy_pause_reason = "corporate_action"; bot->corporate_action_note = note;
    ctx.db().save_bot(*bot, ctx.now_iso());
    notify_local_buy_reservation_released(ctx);
    if (bot->total_shares.is_positive()) set_bot_corp_action_exit_freeze(ctx, *bot);  // V-P1-07
    ctx.touch();
    Json p = bot_payload(*bot, reference, close);
    p["reason"] = note + (bot->total_shares.is_positive()
                              ? "：已暫停買進，並暫時凍結第 3 段移動停利「已武裝 → 出場中」觸發（避免未換算之除權息缺口誤觸停損；TP1／TP2 與已出場單照常），請確認價位後再恢復買進"
                              : "：已暫停買進，請確認價位後再恢復買進");
    EngineEvent ev = make_event("corporate_action_buy_paused", std::move(p));
    ctx.emit_and_notify(ev);
    return ev;
}

}  // namespace gt::engine
