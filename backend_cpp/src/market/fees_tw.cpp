// GridTrader route C - Taiwan fees (see fees_tw.hpp).  Exact integer arithmetic.
#include "market/fees_tw.hpp"

#include "market/lot.hpp"
#include "market/tick_size.hpp"

#include <stdexcept>

namespace gt::market {
namespace {

using core::I128;
using core::Money;
using core::Ratio;
using core::Round;
using core::Shares;

constexpr std::int64_t kE14 = 100'000'000'000'000LL;
constexpr std::int64_t kE18 = 1'000'000'000'000'000'000LL;

I128 mul3(std::int64_t a, std::int64_t b, std::int64_t c) {
    I128 r;
    if (!I128::mul(I128::from_i64(a), I128::from_i64(b), r) || !I128::mul(r, I128::from_i64(c), r)) {
        core::throw_fixed_overflow("tw fee product");
    }
    return r;
}

std::int64_t narrow_or_throw(I128 v, std::int64_t d, Round mode) {
    const auto r = core::narrow(v, d, mode);
    if (!r) core::throw_fixed_overflow("tw fee narrowing");
    return *r;
}

// floor(value + 1e-9) where value = v / unit and 1e-9 == eps units
std::int64_t floor_plus_eps(I128 v, std::int64_t unit, std::int64_t eps) {
    I128 shifted;
    if (!I128::add(v, I128::from_i64(eps), shifted)) core::throw_fixed_overflow("tw fee epsilon");
    return narrow_or_throw(shifted, unit, Round::Floor);
}

Money round2(Money m) { return core::round_to(m, 2, Round::HalfEven); }

TwFeeParams clamp(const TwFeeParams& p) {
    TwFeeParams c = p;
    c.fee_discount = core::max_of(core::min_of(p.fee_discount, Ratio::from_units(1)), Ratio{});
    c.odd_lot_min_fee = core::max_of(p.odd_lot_min_fee, Money{});
    c.common_lot_min_fee = core::max_of(p.common_lot_min_fee, Money{});
    c.stock_tax_rate_pct = core::max_of(p.stock_tax_rate_pct, Ratio{});
    c.etf_tax_rate_pct = core::max_of(p.etf_tax_rate_pct, Ratio{});
    return c;
}

std::string lot_zh(core::OrderLot lot) {
    switch (lot) {
        case core::OrderLot::IntradayOdd: return "盤中零股";
        case core::OrderLot::Common: return "整股";
    }
    return "";
}

std::string eff_tif_name(core::Tif tif) {
    switch (tif) {
        case core::Tif::Day:
        case core::Tif::Rod:
            return "ROD";
        case core::Tif::Ioc: return "IOC";
        case core::Tif::Fok: return "FOK";
    }
    return "ROD";
}

bool is_ioc_fok(core::Tif tif) noexcept { return tif == core::Tif::Ioc || tif == core::Tif::Fok; }

Ratio pct_4dp(std::int64_t numerator_e4, std::int64_t denominator_e4) {
    // round((num / den) * 100, 4) as a Ratio (percent value)
    const std::int64_t e4 = core::mul_div_or_throw(numerator_e4, 1'000'000, denominator_e4, Round::HalfEven);
    return Ratio::from_raw(core::checked_mul(e4, 10'000));
}

void totals(TwOrderPlan& plan, core::Action action) {
    Money gross, comm, tax;
    for (const auto& l : plan.legs) {
        gross += l.gross;
        comm += l.commission;
        tax += l.tax;
    }
    plan.gross = round2(gross);
    plan.commission = round2(comm);
    plan.tax = round2(tax);
    plan.total_fees = round2(plan.commission + plan.tax);
    if (action == core::Action::Buy) {
        plan.net_settlement = round2(plan.gross + plan.total_fees);
    } else {
        plan.net_settlement = round2(plan.gross - plan.total_fees);
    }
}

std::string join_parts(const std::vector<TwLegFee>& legs) {
    std::string out;
    for (const auto& l : legs) {
        if (!out.empty()) out += " + ";
        out += core::format_grouped(l.quantity.count()) + "股(" + lot_zh(l.lot) + ")";
    }
    return out;
}

}  // namespace

std::string_view to_string(TwLotStrategy s) noexcept {
    switch (s) {
        case TwLotStrategy::Empty: return "empty";
        case TwLotStrategy::SingleCommon: return "single_common";
        case TwLotStrategy::MultiCommon499Cap: return "multi_common_499_cap";
        case TwLotStrategy::CommonPlusOdd: return "common_plus_odd";
        case TwLotStrategy::SingleOdd: return "single_odd";
    }
    return "";
}

Money tw_settlement_commission(Shares original_lot, Money gross) {
    const std::int64_t minimum = original_lot.count() >= Shares::kTwLot ? 20 : 1;
    return Money::from_units(std::max(minimum, core::mul_div_or_throw(
        gross.raw(), 1425, 1'000'000LL * Money::kScale, core::Round::Floor)));
}

Money tw_buy_leg_reserve(Shares original_lot, Money gross, Money booked_fee) {
    return gross + core::max_of(booked_fee, tw_settlement_commission(original_lot, gross));
}

TwLegFee tw_leg_fee(core::Action action, Shares quantity, core::Px unit_price, core::OrderLot lot,
                    std::string_view symbol, const TwFeeParams& params) {
    TwLegFee leg;
    leg.quantity = quantity;
    leg.lot = lot;
    leg.gross = (params.gross_override && params.gross_override->is_positive())
                    ? round2(*params.gross_override)
                    : round2(core::notional(unit_price, quantity));
    const Money min_fee = lot == core::OrderLot::IntradayOdd ? params.odd_lot_min_fee : params.common_lot_min_fee;
    // gross(1e-4) * 1425(1e-6) * discount(1e-8) -> 1e-18 TWD
    const I128 raw = mul3(leg.gross.raw(), 1'425, params.fee_discount.raw());
    leg.raw_commission = Money::from_raw(narrow_or_throw(raw, kE14, Round::HalfEven));
    const Money floored = Money::from_units(floor_plus_eps(raw, kE18, 1'000'000'000));
    const bool active = params.fee_discount.is_positive() || min_fee.is_positive();
    leg.hit_min_fee = active && floored < min_fee;
    leg.commission = active ? round2(core::max_of(floored, min_fee)) : Money{};
    if (action == core::Action::Sell) {
        Ratio rate;
        if (is_tw_bond_etf(symbol)) {
            rate = Ratio{};
        } else if (is_tw_etf(symbol)) {
            rate = params.etf_tax_rate_pct;
        } else {
            rate = params.stock_tax_rate_pct;
        }
        // gross(1e-4) * pct(1e-8) / 100 -> 1e-14 TWD; +1e-9 == 1e5 units
        const I128 t = mul3(leg.gross.raw(), rate.raw(), 1);
        leg.tax = Money::from_units(floor_plus_eps(t, kE14, 100'000));
    }
    leg.total_fees = round2(leg.commission + leg.tax);
    return leg;
}

tl::expected<TwOrderPlan, std::string> optimize_tw_order_legs(core::Action action, Shares quantity, core::Px unit_price,
                                                              std::string_view symbol, const TwFeeParams& raw_params,
                                                              core::OrderType order_type, core::Tif tif) {
    const TwFeeParams params = clamp(raw_params);
    const Shares qty = Shares::of(quantity.count() < 0 ? 0 : quantity.count());
    const core::Px price = core::max_of(unit_price, core::Px{});
    TwOrderPlan plan;
    if (qty.count() <= 0 || !price.is_positive()) return plan;
    const std::int64_t q = qty.count();
    std::vector<TwLeg> spec;
    if (order_type == core::OrderType::Mkt || is_ioc_fok(tif)) {
        if (q < 1000 || q % 1000 != 0) {
            return tl::make_unexpected("台股 " + std::string(core::to_string(order_type)) + "/" + eff_tif_name(tif) +
                                       " 委託僅支援 1,000 股整數倍（目前 " + core::format_grouped(q) +
                                       " 股）；含零股的任意股數請改用限價單 LMT + ROD（整股＋零股一次送齊）");
        }
        for (const Shares c : split_common_lots_max499(qty)) spec.push_back(TwLeg{c, core::OrderLot::Common});
        plan.strategy = spec.size() == 1 ? TwLotStrategy::SingleCommon : TwLotStrategy::MultiCommon499Cap;
    } else {
        spec = split_tw_common_odd(qty);
        std::size_t n_common = 0;
        bool has_odd = false;
        for (const auto& l : spec) {
            if (l.lot == core::OrderLot::Common) ++n_common;
            else has_odd = true;
        }
        if (n_common == 0) plan.strategy = TwLotStrategy::SingleOdd;
        else if (has_odd) plan.strategy = TwLotStrategy::CommonPlusOdd;
        else plan.strategy = n_common == 1 ? TwLotStrategy::SingleCommon : TwLotStrategy::MultiCommon499Cap;
    }
    TwFeeParams leg_params = params;
    if (spec.size() > 1) leg_params.gross_override.reset();
    for (const auto& l : spec) {
        if (l.quantity.is_positive()) plan.legs.push_back(tw_leg_fee(action, l.quantity, price, l.lot, symbol, leg_params));
    }
    totals(plan, action);
    switch (plan.strategy) {
        case TwLotStrategy::CommonPlusOdd:
            plan.label_zh = "整股＋零股一次送齊（" + join_parts(plan.legs) + "）";
            break;
        case TwLotStrategy::SingleCommon:
            plan.label_zh = "單筆整股（" + core::format_grouped(q) + " 股）";
            break;
        case TwLotStrategy::MultiCommon499Cap:
            plan.label_zh = "整股依交易所 499 張單筆上限分送（" + join_parts(plan.legs) + "）";
            break;
        case TwLotStrategy::SingleOdd:
        case TwLotStrategy::Empty:
            plan.label_zh = "單筆盤中零股（" + core::format_grouped(q) + " 股，低消 NT$" +
                            core::format_python_g(params.odd_lot_min_fee.raw(), core::Money::kDecimals) + "）";
            break;
    }
    return plan;
}

TwFeeBreakdown compute_tw_order_fees(core::Action action, Shares quantity, core::Px unit_price, std::string_view symbol,
                                     const TwFeeParams& raw_params, core::OrderType order_type, core::Tif tif,
                                     std::optional<core::OrderLot> actual_order_lot) {
    const TwFeeParams params = clamp(raw_params);
    const Shares qty = Shares::of(quantity.count() < 0 ? 0 : quantity.count());
    const core::Px price = core::max_of(unit_price, core::Px{});
    TwFeeBreakdown out;
    out.action = action;
    out.quantity = qty;
    out.unit_price = core::round_to(price, 2, Round::HalfEven);
    if (qty.count() <= 0 || !price.is_positive()) {
        const std::int64_t pct = core::mul_div_or_throw(kTwStatutoryFeeRatePct.raw(), params.fee_discount.raw(),
                                                        Ratio::kScale, Round::HalfEven);
        out.applied_fee_rate_pct = core::round_to(Ratio::from_raw(pct), 4, Round::HalfEven);
        return out;
    }
    TwOrderPlan plan;
    if (actual_order_lot.has_value()) {
        plan.legs.push_back(tw_leg_fee(action, qty, price, *actual_order_lot, symbol, params));
        plan.strategy = *actual_order_lot == core::OrderLot::IntradayOdd ? TwLotStrategy::SingleOdd
                                                                          : TwLotStrategy::SingleCommon;
        plan.label_zh = core::format_grouped(qty.count()) + "股(" + lot_zh(*actual_order_lot) + ")";
        const TwLegFee& leg = plan.legs.front();
        plan.gross = leg.gross;
        plan.commission = leg.commission;
        plan.tax = leg.tax;
        plan.total_fees = leg.total_fees;
        plan.net_settlement = action == core::Action::Buy ? round2(leg.gross + leg.total_fees)
                                                          : round2(leg.gross - leg.total_fees);
    } else {
        core::OrderType eff_type = order_type;
        core::Tif eff_tif = tif;
        const std::int64_t q = qty.count();
        if ((eff_type == core::OrderType::Mkt || is_ioc_fok(eff_tif)) && (q < 1000 || q % 1000 != 0)) {
            eff_type = core::OrderType::Lmt;
            eff_tif = core::Tif::Rod;
        }
        auto r = optimize_tw_order_legs(action, qty, price, symbol, params, eff_type, eff_tif);
        if (!r) throw std::logic_error(r.error());  // unreachable: odd quantities fell back to LMT/ROD above
        plan = std::move(*r);
    }
    out.gross = core::Twd{plan.gross};
    out.commission = core::Twd{plan.commission};
    out.tax = core::Twd{plan.tax};
    out.total_fees = core::Twd{plan.total_fees};
    out.net_settlement = core::Twd{plan.net_settlement};
    out.cash_delta = core::Twd{action == core::Action::Buy ? -plan.net_settlement : plan.net_settlement};
    out.applied_fee_rate_pct = plan.gross.is_positive() ? pct_4dp(plan.commission.raw(), plan.gross.raw()) : Ratio{};
    out.strategy = plan.strategy;
    out.lot_summary_zh = plan.label_zh;
    out.legs = plan.legs;
    return out;
}

}  // namespace gt::market
