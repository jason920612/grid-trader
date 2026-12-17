// GridTrader route C - M4-C1 custom-ETF shared helpers (strategy_engine.py _get_etf_reserved_orders,
// _get_etf_tentative_orders, _get_etf_active_compensations, _get_free_etf_sell_shares, _order_et_date and the quote
// snapshot every ETF decision prices from).
//
//   reserved   open + needs_review orders of the ETF (leg_type custom_etf, bot_id == etf id), de-duplicated
//   tentative  same-day ETF orders still waiting for the broker's final average price (prior-day ones excluded so a
//              delete can never deadlock)
//   active     queued / processing / legacy resting_limit compensation rows of the ETF (source custom_etf)
//   free sell  constituent shares - reserved SELL remainders - active SELL rows; TW additionally the T+0 lock of
//              shares bought today and the broker's T+1 (yd_quantity) cap
// Weighted sums over fixed-point products go through WideAcc (exact 128-bit accumulation, one final rounding).
#pragma once

#include "engine/engine_context.hpp"
#include "market/feeds/feed_types.hpp"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt::engine::etf {

using QuoteMap = std::map<std::string, feeds::Quote>;

// Exact sum of int64 products (128-bit); narrow() rounds ONCE.  Throws core::FixedOverflow on overflow.
class WideAcc {
public:
    void add_product(std::int64_t a, std::int64_t b);
    void add(std::int64_t a) { add_product(a, 1); }
    [[nodiscard]] std::int64_t narrow(std::int64_t d, core::Round mode) const;
    [[nodiscard]] bool positive() const;

private:
    core::I128 v_ = core::I128::from_i64(0);
};

std::string upper_strip(std::string_view s);
std::string owner_name(const storage::CustomEtf& etf);  // "自組ETF {ticker}"
const storage::EtfConstituent* find_constituent(const storage::CustomEtf& etf, std::string_view symbol);
storage::EtfConstituent* find_constituent(storage::CustomEtf& etf, std::string_view symbol);
std::vector<std::string> constituent_symbols(const storage::CustomEtf& etf);

// get_custom_etf (corrupt rows read as absent; codec errors propagate as std::exception).
std::optional<storage::CustomEtf> get_etf(EngineContext& ctx, const std::string& etf_id);
// Throws EngineError("找不到該自組 ETF") when absent.
storage::CustomEtf require_etf(EngineContext& ctx, const std::string& etf_id);
storage::CustomEtf save_etf(EngineContext& ctx, const storage::CustomEtf& etf);

std::vector<storage::OrderRecord> reserved_orders(EngineContext& ctx, const std::string& etf_id, const std::string& symbol = {});
std::vector<storage::OrderRecord> tentative_orders(EngineContext& ctx, const std::string& etf_id, const std::string& symbol = {});
std::vector<storage::QueuedCompensationOrder> active_comps(EngineContext& ctx, const std::string& etf_id,
                                                           const std::string& symbol = {});
std::int64_t cancellable_remainders(EngineContext& ctx, const std::string& etf_id);
Shares free_sell_shares(EngineContext& ctx, const storage::CustomEtf& etf, const std::string& symbol,
                        const std::string& exclude_comp_id = {});
[[nodiscard]] bool reserved_status(core::OrderStatus s) noexcept;  // RESERVED_ORDER_STATUSES
// _order_et_date: effective / submitted market date, else created_at in the market time zone ("" when unknown).
std::string order_et_date(EngineContext& ctx, const storage::OrderRecord& o);

// Prefetch + one broker quote per symbol; a throwing adapter yields a zero-price stale quote (never usable).
QuoteMap fetch_quotes(EngineContext& ctx, const std::vector<std::string>& symbols);
// Python Quote.price of a usable quote ("" / missing -> nullopt).
std::optional<Px> usable_price(EngineContext& ctx, const QuoteMap& quotes, const std::string& symbol);

inline std::int64_t share_increment(const AccountProfile& profile, storage::TifType tif) {
    const bool immediate = tif == storage::TifType::Ioc || tif == storage::TifType::Fok;
    return profile.tw() && immediate ? Shares::kTwLot : 1;
}

inline Shares tradable_quantity(Shares qty, std::int64_t increment) {
    return Shares::of(qty.count() / increment * increment);
}

// _optimize_tw_legs quantities (TW minimum-cost whole + odd decomposition; US: one leg).
std::vector<Shares> optimize_tw_legs(EngineContext& ctx, core::Action action, Shares qty, Px limit,
                                     const std::string& symbol, storage::TifType tif);

// Python f"{x:.2f}" (no thousands separator; fmt2 is the grouped f"{x:,.2f}").
std::string px2(Px p);
std::string money2(Money m);

// Percent helpers on fixed point.
Ratio pct_of(Money part, Money whole);              // round(part / whole x 100, 2); 0 when whole <= 0
Json ratio_json(Ratio r);                           // percent / weight as a JSON number (4 dp)
Money money_pct(Money m, Ratio pct);                // round(m x pct / 100, 2)
Px px_scale_pct(Px p, Ratio pct, bool up);          // p x (1 +/- pct / 100) at 1e-4 (half-even), before tick snap

// main.py enqueue_telegram_events on an HTTP result already pushed through ctx.emit_and_notify: adds account_id /
// account_label (settings account_label stripped, else DEFAULT_ACCOUNT_LABELS) when missing and "_notified": true
// (so the route never pushes the same event a second time).
Json tag_pushed_event(EngineContext& ctx, Json payload);

}  // namespace gt::engine::etf
