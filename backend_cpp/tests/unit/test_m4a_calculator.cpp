// M4-A calculator parity: the fixed-point engine::calc port against tests/golden/calculator_m4a.json, generated from the
// REAL backend/engine/calculator.py by tools/parity/gen_golden_m4a.py (640 vectors: tranche plans US / TW incl. ETF and
// bond-ETF tick ladders, take-profit tiers with filled / in-flight / exiting history, profit skim).  C++ must equal
// the exact-decimal value of every vector; Python equals it bit for bit except the listed exact rounding ties.
#include "doctest_include.hpp"

#include "engine/calculator.hpp"
#include "golden_support.hpp"

using namespace gt;
using namespace gt::engine;
namespace g = gt::golden;

namespace {

std::vector<core::Ratio> ratios(const g::Json& arr) {
    std::vector<core::Ratio> v;
    for (const auto& x : arr) v.push_back(g::ratio(x));
    return v;
}

core::Market market_of(const g::Json& v) { return g::str(v) == "TW" ? core::Market::TW : core::Market::US; }

}  // namespace

TEST_SUITE("m4a.calculator") {
    TEST_CASE("golden: compute_tranche_plan (US + TW, deep_dip / swing_high, T1 anchor, fee-adjusted shares)") {
        const auto& gj = g::load("calculator_m4a.json");
        std::int64_t n = 0, known = 0;
        for (const auto& c : gj["plans"]) {
            calc::TranchePlanInput in;
            in.budget = g::money(c["budget"]);
            in.tranche_weights = ratios(c["weights"]);
            in.buy_drops_pct = ratios(c["drops"]);
            in.anchor_mode = g::str(c["anchor"]) == "deep_dip" ? storage::AnchorMode::DeepDip : storage::AnchorMode::SwingHigh;
            in.reference_high = g::px(c["ref_high"]);
            in.current_price = g::px(c["current"]);
            if (!g::str(c["t1_anchor"]).empty()) in.t1_anchor_price = g::px(c["t1_anchor"]);
            in.fee_rate = g::ratio(c["fee_rate"]);
            in.market = market_of(c["market"]);
            in.symbol = g::str(c["symbol"]);
            const auto plan = calc::compute_tranche_plan(in);
            const auto& ex = c["expected"];
            REQUIRE(plan.size() == ex.size());
            for (std::size_t i = 0; i < plan.size(); ++i) {
                INFO("plan vector ", n, " tranche ", i);
                CHECK(plan[i].trigger_price == g::px(ex[i]["trigger"]));
                CHECK(plan[i].planned_shares == core::Shares::of(g::i64(ex[i]["planned"])));
                CHECK(plan[i].allocated_usd == g::money(ex[i]["allocated"]));
                CHECK(plan[i].weight_pct == g::ratio(ex[i]["weight"]));
                CHECK(plan[i].index == static_cast<std::int64_t>(i) + 1);
            }
            if (!g::flag(c["python_equal"])) ++known;
            ++n;
        }
        CHECK(n == 240);
        MESSAGE("tranche plans: ", n, " vectors, ", known, " exact-tie known differences");
    }

    TEST_CASE("golden: compute_tp_tiers (planned shares, statuses, labels, TW / US target prices)") {
        const auto& gj = g::load("calculator_m4a.json");
        std::int64_t n = 0;
        for (const auto& c : gj["tiers"]) {
            std::vector<storage::TakeProfitTierState> existing;
            for (const auto& t : c["existing"]) {
                storage::TakeProfitTierState s;
                s.tier = g::i64(t["tier"]);
                s.planned_shares = core::Shares::of(g::i64(t["planned"]));
                s.filled_shares = core::Shares::of(g::i64(t["filled"]));
                s.status = core::parse_enum<core::TierStatus>(g::str(t["status"])).value();
                s.exit_active = g::flag(t["exit_active"]);
                existing.push_back(s);
            }
            calc::TpTierInput in{core::Shares::of(g::i64(c["total"])), g::px(c["avg"]), g::ratio(c["tp1"]), g::ratio(c["tp2"]),
                                 g::ratio(c["trail"]), g::px(c["high"]), g::flag(c["armed"]),
                                 existing.empty() ? nullptr : &existing, market_of(c["market"]), g::str(c["symbol"])};
            const auto tiers = calc::compute_tp_tiers(in);
            const auto& ex = c["expected"];
            REQUIRE(tiers.size() == 3);
            for (std::size_t i = 0; i < 3; ++i) {
                INFO("tier vector ", n, " tier ", i + 1);
                CHECK(tiers[i].planned_shares == core::Shares::of(g::i64(ex[i]["planned"])));
                CHECK(tiers[i].filled_shares == core::Shares::of(g::i64(ex[i]["filled"])));
                CHECK(core::to_string(tiers[i].status) == g::str(ex[i]["status"]));
                CHECK(tiers[i].label == g::str(ex[i]["label"]));
                CHECK(tiers[i].exit_active == g::flag(ex[i]["exit_active"]));
                CHECK(tiers[i].target_price == g::opt_px(ex[i]["target"]));
            }
            ++n;
        }
        CHECK(n == 200);
    }

    TEST_CASE("golden: compute_profit_skim (gross, fee, realized, principal, skim, compounded)") {
        const auto& gj = g::load("calculator_m4a.json");
        std::int64_t n = 0;
        for (const auto& c : gj["skims"]) {
            const std::string fee = g::str(c["fee"]);
            const auto r = calc::compute_profit_skim(core::Shares::of(g::i64(c["qty"])), g::px(c["avg"]), g::px(c["sell"]),
                                                     g::ratio(c["ratio"]), core::Ratio::from_raw(80'000),
                                                     fee.empty() ? std::nullopt : std::optional<core::Money>(g::money(c["fee"])));
            const auto& ex = c["expected"];
            INFO("skim vector ", n);
            CHECK(r.gross_proceeds == g::money(ex["gross"]));
            CHECK(r.fee == g::money(ex["fee"]));
            CHECK(r.net_proceeds == g::money(ex["net"]));
            CHECK(r.cost_basis == g::money(ex["cost"]));
            CHECK(r.realized_profit == g::money(ex["realized"]));
            CHECK(r.principal_returned == g::money(ex["principal"]));
            CHECK(r.profit_skimmed == g::money(ex["skimmed"]));
            CHECK(r.profit_compounded == g::money(ex["compounded"]));
            ++n;
        }
        CHECK(n == 200);
        const auto& st = gj["stats"];
        CHECK(g::i64(st["vectors"]) == 640);
        MESSAGE("calculator golden: ", g::i64(st["python_equal"]), " / 640 bit-identical to Python, ",
                g::i64(st["boundary_differences"]), " exact-tie boundaries (C++ = exact decimal)");
    }

    TEST_CASE("pure helpers: three-tier split, fee rates, untradable reason, preview totals") {
        using core::Shares;
        CHECK(calc::split_whole_shares_three_tiers(Shares::of(0)) == std::array<Shares, 3>{Shares{}, Shares{}, Shares{}});
        CHECK(calc::split_whole_shares_three_tiers(Shares::of(1)) == std::array<Shares, 3>{Shares{}, Shares{}, Shares::of(1)});
        CHECK(calc::split_whole_shares_three_tiers(Shares::of(2)) == std::array<Shares, 3>{Shares::of(1), Shares{}, Shares::of(1)});
        CHECK(calc::split_whole_shares_three_tiers(Shares::of(10)) == std::array<Shares, 3>{Shares::of(3), Shares::of(3), Shares::of(4)});
        storage::AppSettings s;
        CHECK(calc::effective_buy_fee_rate(core::Market::US, s) == core::Ratio::from_raw(80'000));   // 0.0008
        CHECK(calc::effective_buy_fee_rate(core::Market::TW, s) == core::Ratio::from_raw(28'500));   // 0.001425 x 0.2
        CHECK(calc::effective_roundtrip_cost_rate(core::Market::TW, s, "2330") == core::Ratio::from_raw(357'000));
        CHECK(calc::effective_roundtrip_cost_rate(core::Market::TW, s, "0050") == core::Ratio::from_raw(157'000));
        CHECK(calc::effective_roundtrip_cost_rate(core::Market::TW, s, "00679B") == core::Ratio::from_raw(57'000));
        calc::PreviewInput p;
        p.plan.budget = core::Money::from_units(10'000);
        p.plan.tranche_weights = {core::Ratio::from_units(25), core::Ratio::from_units(31), core::Ratio::from_units(44)};
        p.plan.buy_drops_pct = {core::Ratio{}, core::Ratio::from_units(10), core::Ratio::from_units(20)};
        p.plan.reference_high = core::parse_px("100").value();
        p.plan.current_price = core::parse_px("100").value();
        p.tp1_pct = core::Ratio::from_units(18);
        p.tp2_pct = core::Ratio::from_units(30);
        p.trailing_stop_pct = core::Ratio::from_units(9);
        const auto pv = calc::estimate_preview(p);
        CHECK(pv.immediate_tranches == std::vector<std::int64_t>{1});
        CHECK(pv.tranches[0].planned_shares == Shares::of(24));  // floor(2,500 / (100 x 1.0008))
        CHECK(pv.tranches[1].trigger_price == core::parse_px("90").value());
        CHECK(pv.tranches[2].trigger_price == core::parse_px("80").value());
        CHECK(pv.total_planned_shares == Shares::of(24 + 34 + 54));
        CHECK(pv.tp_preview_after_t1[0].target_price == core::parse_px("118").value());
        CHECK(pv.untradable_reason.empty());
        p.plan.budget = core::Money::from_units(50);
        CHECK(calc::estimate_preview(p).untradable_reason == "預算不足以買進任何一批（每批皆不足 1 股），請提高總投入額度");
    }
}
