// GridTrader route C - rejection classifier (see reject_classifier.hpp).
#include "market/reject_classifier.hpp"

#include "core/text.hpp"

#include <array>
#include <vector>
#include <string>
#include <utility>

namespace gt::market {
namespace {

using core::RejectCategory;
using RC = RejectCategory;

struct KeywordRule {
    RC category;
    std::vector<std::string_view> keywords;
};

// Ordered: first match wins (most specific causes first).  Keywords are lower case.
const std::array<KeywordRule, 8>& rules() {
    static const std::array<KeywordRule, 8> kRules = {{
        {RC::CaExpired, {"憑證過期", "憑證已過期", "ca expired", "certificate expired", "caexpired"}},
        {RC::SystemMaintenance, {"系統維護", "維護中", "maintenance", "http 503"}},
        {RC::RateLimited,
         {"過於頻繁", "頻率限制", "流量限制", "too many requests", "rate limit", "throttl", "http 429",
          "覆蓋同步", "同步降級", "連線降級", "重連對帳", "尚未就緒", "尚未完成連線", "連線已中斷"}},
        {RC::DispositionPrepayRequired, {"處置", "預收", "全額交割", "prepay", "disposition"}},
        {RC::InsufficientSellableQty,
         {"庫存不足", "可賣股數不足", "股數不足", "餘股不足", "現股不足", "賣出股數超過", "insufficient position",
          "insufficient shares", "not enough shares", "no position"}},
        {RC::CashOrQuotaLimit,
         {"餘額不足", "金額不足", "額度不足", "超過額度", "交割款不足", "購買力不足", "資金不足", "insufficient funds",
          "insufficient buying power", "insufficient balance", "exceed credit"}},
        {RC::OutOfPriceBand,
         {"漲跌停", "漲停", "跌停", "超出價格", "價格超出", "price limit", "price band", "limit up", "limit down",
          "out of price range"}},
        {RC::MarketClosed,
         {"非交易時間", "非交易時段", "未開盤", "已收盤", "休市", "市場關閉", "暫停交易", "停止交易", "停牌", "halt",
          "market closed", "market is closed", "not in trading", "outside trading"}},
    }};
    return kRules;
}

std::pair<std::int64_t, std::int64_t> retry_delays(RC c) noexcept {  // (BUY, SELL)
    switch (c) {
        case RC::MarketClosed: return {60, 30};
        case RC::OutOfPriceBand: return {20, 15};
        case RC::InsufficientSellableQty: return {60, 60};
        case RC::CashOrQuotaLimit: return {120, 60};
        case RC::DispositionPrepayRequired: return {300, 120};
        case RC::CaExpired: return {600, 600};
        case RC::RateLimited: return {30, 20};
        case RC::SystemMaintenance: return {120, 60};
        case RC::Other: return {30, 15};
    }
    return {30, 15};
}

std::int64_t pow2_capped(std::int64_t base, std::int64_t exp, std::int64_t cap) noexcept {
    std::int64_t v = base;
    for (std::int64_t i = 0; i < exp && v < cap; ++i) v *= 2;
    return v < cap ? v : cap;
}

}  // namespace

RejectCategory classify_rejection(std::string_view message, std::string_view error_code) {
    const std::string code = core::text::ascii_lower(core::text::py_strip(error_code));
    if (code == "system_maintenance") return RC::SystemMaintenance;
    if (code == "ca_expired") return RC::CaExpired;
    if (code == "rate_limited" || code == "broker_unhealthy") return RC::RateLimited;
    if (code == "closing_auction_restricted" || code == "market_closed") return RC::MarketClosed;
    const std::string txt = core::text::ascii_lower(core::text::py_strip(message));
    if (txt.empty()) return RC::Other;
    for (const auto& rule : rules()) {
        for (const std::string_view k : rule.keywords) {
            if (core::text::contains(txt, k)) return rule.category;
        }
    }
    return RC::Other;
}

bool is_counting_rejection(RejectCategory category) noexcept { return category == RC::Other; }

std::int64_t non_counting_retry_delay_sec(RejectCategory category, core::Action side) noexcept {
    const auto [buy, sell] = retry_delays(category);
    return side == core::Action::Sell ? sell : buy;
}

std::string_view reject_label_zh(RejectCategory category, core::Market market) noexcept {
    const bool us = market == core::Market::US;
    switch (category) {
        case RC::MarketClosed: return "非交易時段／市場未開放";
        case RC::OutOfPriceBand: return us ? "超出交易所允許委託價格範圍" : "超出漲跌停價格範圍";
        case RC::InsufficientSellableQty: return "可賣庫存不足";
        case RC::CashOrQuotaLimit: return "資金或額度不足";
        case RC::DispositionPrepayRequired: return us ? "預收款券或可用額度不足" : "處置股需預收款券";
        case RC::CaExpired: return "CA 憑證過期";
        case RC::RateLimited: return "券商流量／頻率限制";
        case RC::SystemMaintenance: return "券商系統維護中";
        case RC::Other: return "其他券商拒單";
    }
    return "";
}

RejectDecision decide_rejection(RejectCategory category, core::Action side, std::int64_t prior_buy_rejects,
                                std::int64_t prior_sell_rejects) noexcept {
    RejectDecision d;
    d.counts_toward_backoff = is_counting_rejection(category);
    d.consecutive_buy_rejects = prior_buy_rejects;
    d.consecutive_sell_rejects = prior_sell_rejects;
    if (side == core::Action::Sell) {
        if (d.counts_toward_backoff) {
            d.consecutive_sell_rejects = prior_sell_rejects + 1;
            const std::int64_t exp = d.consecutive_sell_rejects - 1 < 0 ? 0 : (d.consecutive_sell_rejects - 1 > 6 ? 6 : d.consecutive_sell_rejects - 1);
            d.backoff_sec = pow2_capped(15, exp, 120);
        } else {
            d.backoff_sec = non_counting_retry_delay_sec(category, side);
        }
        return d;  // protective exits never pause the bot
    }
    if (!d.counts_toward_backoff) {
        d.backoff_sec = non_counting_retry_delay_sec(category, side);
        return d;
    }
    d.consecutive_buy_rejects = prior_buy_rejects + 1;
    const std::int64_t exp = d.consecutive_buy_rejects - 1 < 0 ? 0 : (d.consecutive_buy_rejects - 1 > 10 ? 10 : d.consecutive_buy_rejects - 1);
    d.backoff_sec = pow2_capped(30, exp, 600);
    d.may_pause_bot = true;
    return d;
}

std::int64_t comp_requeue_delay_sec(RejectCategory category, core::Action side) noexcept {
    const std::int64_t d = non_counting_retry_delay_sec(category, side);
    return d < 60 ? 60 : (d > 300 ? 300 : d);
}

}  // namespace gt::market
