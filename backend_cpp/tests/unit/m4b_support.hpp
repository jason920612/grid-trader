// M4-B scenario-test support (on top of m4a_support.hpp): live quote builder, direct bot fixtures and the Phase 20
// market-semantic wording checker (backend/tests/test_market_semantic_wording.py US_ONLY / TW_ONLY lists, plus the
// route C rule that a TW account never reads "T+1").
#pragma once

#include "m4a_support.hpp"

#include "engine/bot_legs.hpp"
#include "engine/calculator.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace m4b {

using namespace m4a;

inline feeds::Quote live_quote(const std::string& sym, const char* price, core::Market m, bool rth_ready = true,
                               std::int64_t ts_utc_ms = 0) {
    feeds::Quote q;
    q.symbol = sym;
    q.price = px(price);
    q.prev_close = q.price;
    q.high_52w = q.price.times(2);
    q.source = m == core::Market::TW ? feeds::QuoteSource::ShioajiTw : feeds::QuoteSource::ShioajiUs;
    q.rth_session_ready = rth_ready;
    q.origin = feeds::QuoteOrigin::StreamTick;  // M4-Fix-2 P1-14: explicit (a default Quote is never trigger-grade)
    q.ts_utc_ms = ts_utc_ms;
    return q;
}

inline void set_quote(Env& e, const std::string& sym, const char* price, bool rth_ready = true) {
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    // Leave ts_utc_ms = 0 so MockBroker::get_quote stamps clock->now_utc_ms() dynamically across test clock jumps.
    e.mock->full_quotes[sym] = live_quote(sym, price, core::market_of(e.settings.broker_type), rth_ready);
}

// A holding wide_grid bot saved directly (tiers 1/2 filled, Tier 3 armed) - the trailing exit fixture.
inline storage::BotConfig holding_bot(Env& e, const std::string& sym, std::int64_t shares, const char* avg, const char* high) {
    storage::BotConfig b;
    b.id = "bot-" + sym + "-fx";
    b.name = sym + " 測試機器人";
    b.symbol = sym;
    b.broker_mode = e.settings.broker_type;
    b.status = core::BotStatus::Trailing;
    b.budget_usd = money("1000000");
    b.total_shares = Shares::of(shares);
    b.avg_cost = px(avg);
    b.total_cost_basis = core::notional(px(avg), Shares::of(shares));
    b.trailing_high_price = px(high);
    b.trailing_armed = true;
    b.tranches.clear();
    for (std::int64_t t = 1; t <= 3; ++t) {
        storage::TakeProfitTierState tier;
        tier.tier = t;
        tier.label = "TP" + std::to_string(t);
        tier.sell_ratio_pct = Ratio::from_units(t == 3 ? 34 : 33);
        if (t < 3) {
            tier.planned_shares = Shares::of(100);
            tier.filled_shares = Shares::of(100);
            tier.status = core::TierStatus::Filled;
        } else {
            tier.planned_shares = Shares::of(shares);
            tier.status = core::TierStatus::Armed;
        }
        b.tp_tiers.push_back(tier);
    }
    return e.ledger->save_bot(b, e.ctx->now_iso());
}

// ------------------------------------------------------------------------------------------ Phase 20 wording
inline bool word_hit(const std::string& text, const std::string& w) {
    const auto alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    for (std::size_t p = text.find(w); p != std::string::npos; p = text.find(w, p + 1)) {
        const bool left = p == 0 || !alpha(text[p - 1]);
        const bool right = p + w.size() >= text.size() || !alpha(text[p + w.size()]);
        if (left && right) return true;
    }
    return false;
}

inline bool digits_hit(const std::string& text, const std::string& code) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    for (std::size_t p = text.find(code); p != std::string::npos; p = text.find(code, p + 1)) {
        if ((p == 0 || !digit(text[p - 1])) && (p + code.size() >= text.size() || !digit(text[p + code.size()]))) return true;
    }
    return false;
}

inline std::vector<std::string> wording_violations(const std::vector<std::string>& texts, core::Market m) {
    static const std::vector<std::string> us_only{"美股", "美東", "NYSE", "NASDAQ", "納斯達克", "複委託", "美元", "美金", "夜盤",
                                                  "09:30", "16:00", "21:30", "22:30", "T+1"};
    static const std::vector<std::string> us_words{"ET", "RTH", "SEC", "TAF", "USD", "NVDA", "SMH", "VOO", "QQQ", "AAPL", "TSLA", "SPY", "SOXX"};
    static const std::vector<std::string> tw_only{"台股", "證交所", "TWSE", "TPEx", "上市櫃", "上櫃", "零股", "整股", "漲停", "跌停", "08:30", "13:30",
                                                  "T+2", "當沖", "證交稅", "台幣", "新台幣", "NT$", "處置股", "除權息", "颱風", "集合競價"};
    static const std::vector<std::string> tw_words{"ROD", "TWD"};
    static const std::vector<std::string> tw_codes{"2330", "0050", "006208", "00878"};
    std::vector<std::string> bad;
    for (const auto& t : texts) {
        if (m == core::Market::TW) {
            for (const auto& w : us_only) if (t.find(w) != std::string::npos) bad.push_back(w + " :: " + t);
            for (const auto& w : us_words) if (word_hit(t, w)) bad.push_back(w + " :: " + t);
            for (std::size_t p = t.find('$'); p != std::string::npos; p = t.find('$', p + 1)) {
                const bool nt = p >= 2 && t.compare(p - 2, 2, "NT") == 0;
                if (!nt && p + 1 < t.size() && (std::isdigit(static_cast<unsigned char>(t[p + 1])) != 0)) bad.push_back("$ :: " + t);
            }
        } else {
            for (const auto& w : tw_only) if (t.find(w) != std::string::npos) bad.push_back(w + " :: " + t);
            for (const auto& w : tw_words) if (word_hit(t, w)) bad.push_back(w + " :: " + t);
            for (const auto& c : tw_codes) if (digits_hit(t, c)) bad.push_back(c + " :: " + t);
        }
    }
    return bad;
}

inline void collect_strings(const engine::Json& j, std::vector<std::string>& out) {
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        const bool human = std::any_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80 || c == '$'; });
        if (human) out.push_back(s);
    } else if (j.is_object() || j.is_array()) {
        for (const auto& v : j) collect_strings(v, out);
    }
}

inline std::vector<std::string> event_texts(const std::vector<engine::EngineEvent>& evs) {
    std::vector<std::string> out;
    for (const auto& e : evs) {
        // the order / bot / item snapshots carry user data (bot names, notes) - only the engine's own sentences count
        for (const char* k : {"reason", "message"}) {
            if (e.payload.contains(k)) collect_strings(e.payload[k], out);
        }
    }
    return out;
}

inline bool has_event(const std::vector<engine::EngineEvent>& evs, const std::string& type) {
    return std::any_of(evs.begin(), evs.end(), [&](const auto& e) { return e.type == type; });
}

}  // namespace m4b
