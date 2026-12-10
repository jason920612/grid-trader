// Phase 20 market-semantic wording guard - a self-contained port of backend/tests/test_market_semantic_wording.py:
// US_ONLY / US_ONLY_RE (incl. the bare-dollar amount `(?<!NT)\$\s?[-+]?\d`), TW_ONLY / TW_ONLY_RE, KIND_FORBIDDEN and
// `_kind`, plus the route-C rule that a TW text never contains "T+1".  No engine includes.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace phase20 {

inline const std::vector<std::string_view> kTwAccounts{"paper_tw", "shioaji_tw_sim", "shioaji_tw_live"};
inline const std::vector<std::string_view> kUsAccounts{"paper", "shioaji_sim", "shioaji_live", "ibkr"};

// Wording that only exists on the US market (must never reach a TW account)
inline const std::vector<std::string_view> kUsOnly{"美股", "美東", "NYSE", "NASDAQ", "納斯達克", "複委託", "美元",
                                                   "美金", "夜盤", "09:30", "16:00", "21:30", "22:30"};
inline const std::vector<std::string_view> kUsOnlyWords{"ET",   "RTH", "SEC", "TAF", "USD", "NVDA", "SMH",
                                                        "VOO",  "QQQ", "AAPL", "TSLA", "SPY", "SOXX"};
inline constexpr std::string_view kRouteCTwForbidden = "T+1";  // route C: TW settles T+2, never "T+1"
// Wording that only exists on the TW market (must never reach a US account)
inline const std::vector<std::string_view> kTwOnly{"台股", "證交所", "TWSE", "TPEx", "上市櫃", "上櫃", "零股", "整股",
                                                   "漲停", "跌停", "08:30", "13:30", "T+2", "當沖", "證交稅", "台幣",
                                                   "新台幣", "NT$", "處置股", "除權息", "颱風", "集合競價"};
inline const std::vector<std::string_view> kTwOnlyWords{"ROD", "TWD"};
inline const std::vector<std::string_view> kTwCodes{"2330", "0050", "006208", "00878"};

enum class Kind { Paper, Sim, Live, Ibkr };
inline Kind kind_of(std::string_view acct) {  // _kind
    if (acct.substr(0, 5) == "paper") return Kind::Paper;
    if (acct == "ibkr") return Kind::Ibkr;
    return acct.size() >= 4 && acct.substr(acct.size() - 4) == "_sim" ? Kind::Sim : Kind::Live;
}
inline const std::vector<std::string_view>& kind_forbidden(Kind k) {  // KIND_FORBIDDEN
    static const std::vector<std::string_view> paper{"已送至永豐", "送至券商", "券商委託已送出", "CA 憑證", "真實扣款",
                                                     "銀行交割戶", "大戶投"};
    static const std::vector<std::string_view> sim{"真實資金", "真實交割違約"};
    static const std::vector<std::string_view> live{"紙上模擬", "虛擬資金"};
    static const std::vector<std::string_view> ibkr{"永豐", "複委託", "Shioaji", "大戶投"};
    switch (k) {
        case Kind::Paper: return paper;
        case Kind::Sim: return sim;
        case Kind::Live: return live;
        case Kind::Ibkr: return ibkr;
    }
    return paper;
}

inline bool is_tw_account(std::string_view acct) {
    for (const auto a : kTwAccounts) {
        if (a == acct) return true;
    }
    return false;
}

// One UTF-8 code point at s[i] (0 bytes when invalid / at the end).
inline std::size_t decode_utf8(std::string_view s, std::size_t i, char32_t& cp) {
    if (i >= s.size()) return 0;
    const auto b0 = static_cast<unsigned char>(s[i]);
    std::size_t len = 1;
    if (b0 < 0x80U) {
        cp = b0;
        return 1;
    }
    if ((b0 & 0xE0U) == 0xC0U) {
        len = 2;
        cp = b0 & 0x1FU;
    } else if ((b0 & 0xF0U) == 0xE0U) {
        len = 3;
        cp = b0 & 0x0FU;
    } else if ((b0 & 0xF8U) == 0xF0U) {
        len = 4;
        cp = b0 & 0x07U;
    } else {
        return 0;
    }
    if (i + len > s.size()) return 0;
    for (std::size_t k = 1; k < len; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3FU);
    return len;
}
// Python re `\d` (ASCII + full-width digits) and `\s` (str.isspace) on one code point.
inline bool py_digit(char32_t cp) { return (cp >= U'0' && cp <= U'9') || (cp >= 0xFF10U && cp <= 0xFF19U); }
inline bool py_space(char32_t cp) {
    return (cp >= 0x09U && cp <= 0x0DU) || (cp >= 0x1CU && cp <= 0x20U) || cp == 0x85U || cp == 0xA0U || cp == 0x1680U ||
           (cp >= 0x2000U && cp <= 0x200AU) || cp == 0x2028U || cp == 0x2029U || cp == 0x202FU || cp == 0x205FU ||
           cp == 0x3000U;
}

// (?<!NT)\$\s?[-+]?\d
inline bool bare_dollar_amount(std::string_view t) {
    for (std::size_t p = t.find('$'); p != std::string_view::npos; p = t.find('$', p + 1)) {
        if (p >= 2 && t.substr(p - 2, 2) == "NT") continue;
        std::size_t q = p + 1;
        char32_t cp = 0;
        std::size_t n = decode_utf8(t, q, cp);
        if (n != 0 && py_space(cp)) {
            q += n;
            n = decode_utf8(t, q, cp);
        }
        if (n != 0 && (cp == U'-' || cp == U'+')) {
            q += n;
            n = decode_utf8(t, q, cp);
        }
        if (n != 0 && py_digit(cp)) return true;
    }
    return false;
}

// (?<![A-Za-z])WORD(?![A-Za-z])
inline bool word_hit(std::string_view t, std::string_view w) {
    const auto alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    for (std::size_t p = t.find(w); p != std::string_view::npos; p = t.find(w, p + 1)) {
        if ((p == 0 || !alpha(t[p - 1])) && (p + w.size() >= t.size() || !alpha(t[p + w.size()]))) return true;
    }
    return false;
}

// (?<!\d)(?:2330|0050|006208|00878)(?!\d)
inline bool code_hit(std::string_view t, std::string_view code) {
    const auto digit_before = [&](std::size_t p) {
        if (p >= 1 && t[p - 1] >= '0' && t[p - 1] <= '9') return true;
        char32_t cp = 0;
        return p >= 3 && decode_utf8(t, p - 3, cp) == 3 && py_digit(cp);
    };
    for (std::size_t p = t.find(code); p != std::string_view::npos; p = t.find(code, p + 1)) {
        char32_t cp = 0;
        const std::size_t e = p + code.size();
        if (!digit_before(p) && !(decode_utf8(t, e, cp) != 0 && py_digit(cp))) return true;
    }
    return false;
}

// wrong_market_hits(text, market) + the route-C "T+1" rule on TW
inline std::vector<std::string> wrong_market_hits(std::string_view t, bool tw_market) {
    std::vector<std::string> hits;
    if (tw_market) {
        for (const auto w : kUsOnly) {
            if (t.find(w) != std::string_view::npos) hits.emplace_back(w);
        }
        if (bare_dollar_amount(t)) hits.emplace_back("(?<!NT)\\$\\s?[-+]?\\d");
        for (const auto w : kUsOnlyWords) {
            if (word_hit(t, w)) hits.emplace_back(w);
        }
        if (t.find(kRouteCTwForbidden) != std::string_view::npos) hits.emplace_back(kRouteCTwForbidden);
    } else {
        for (const auto w : kTwOnly) {
            if (t.find(w) != std::string_view::npos) hits.emplace_back(w);
        }
        for (const auto w : kTwOnlyWords) {
            if (word_hit(t, w)) hits.emplace_back(w);
        }
        for (const auto c : kTwCodes) {
            if (code_hit(t, c)) hits.emplace_back(c);
        }
    }
    return hits;
}

// semantic_violations(texts, acct): "acct: [hits] :: text" per offending text.
inline std::vector<std::string> semantic_violations(const std::vector<std::string>& texts, std::string_view acct) {
    std::vector<std::string> bad;
    const bool tw = is_tw_account(acct);
    for (const auto& t : texts) {
        std::vector<std::string> hits = wrong_market_hits(t, tw);
        for (const auto w : kind_forbidden(kind_of(acct))) {
            if (t.find(w) != std::string::npos) hits.emplace_back(w);
        }
        if (hits.empty()) continue;
        std::string line = std::string(acct) + ": [";
        for (std::size_t i = 0; i < hits.size(); ++i) line += (i == 0 ? "" : ", ") + hits[i];
        bad.push_back(line + "] :: " + t.substr(0, 400));
    }
    return bad;
}

}  // namespace phase20
