// M2 storage tests, part 2: the Pydantic-compatible codecs (float boundary, defaults, validators, legacy upgrades).
#include "doctest_include.hpp"

#include "storage/codec_bot.hpp"
#include "storage/codec_comp.hpp"
#include "storage/codec_etf.hpp"
#include "storage/codec_order.hpp"
#include "storage/codec_settings.hpp"

using namespace gt;
using namespace gt::storage;
using namespace gt::storage::codec;

namespace {
Json j(const char* text) { return parse_json(text); }
core::Px px(const char* s) { return core::parse_px(s).value(); }
}  // namespace

TEST_SUITE("m2.codec.numbers") {
    TEST_CASE("float -> fixed point: shortest repr, half-even, exact sticky bit; fixed point -> exact double") {
        CHECK(number_to_raw(Json(0.1 + 0.2), 8, {}, "x") == 30'000'000);
        CHECK(number_to_raw(Json(612.3333333333334), 4, {}, "x") == 6'123'333);
        CHECK(number_to_raw(Json(0.00005), 4, {}, "x") == 0);  // shortest repr "0.00005": exact tie -> even
        CHECK(number_to_raw(Json(0.00015), 4, {}, "x") == 2);
        CHECK(number_to_raw(Json(-2.5e-9), 8, {}, "x") == 0);
        CHECK(number_to_raw(Json(25), 4, {}, "x") == 250'000);  // ints accepted by float fields
        CHECK_THROWS_AS(number_to_raw(Json(1e300), 4, {}, "x"), CodecError);
        CHECK_THROWS_AS(number_to_raw(Json("1.5"), 4, {}, "x"), CodecError);
        CHECK_THROWS_AS(number_to_raw(Json(true), 4, {}, "x"), CodecError);
        Bounds gt0;
        gt0.gt = 0.0;
        CHECK_THROWS_AS(number_to_raw(Json(0.0), 4, gt0, "x"), CodecError);
        CHECK(raw_to_double(1, 4) == 0.0001);
        CHECK(raw_to_double(6'125'000, 4) == 612.5);
        CHECK(raw_to_double(30'000'000, 8) == 0.3);
        CHECK(raw_to_double(9'007'199'254'740'993, 4) == 900719925474.0993);  // beyond 2^53: correctly rounded
    }
    TEST_CASE("Python float round() semantics and repr") {
        CHECK(round_like_python(Json(2.675), 2, 8, "w") == 267'000'000);  // 2.67499999... in binary
        CHECK(round_like_python(Json(0.125), 2, 8, "w") == 12'000'000);   // exact tie -> even
        CHECK(round_like_python(Json(0.375), 2, 8, "w") == 38'000'000);
        CHECK(round_like_python(Json(33.333), 2, 8, "w") == 3'333'000'000);
        CHECK(round_like_python(Json(-1.005), 2, 8, "w") == -100'000'000);
        CHECK(python_float_repr(250'000, 4) == "25.0");
        CHECK(python_float_repr(6'125'000, 4) == "612.5");
        CHECK(python_float_repr(1, 4) == "0.0001");
        CHECK(python_float_repr(1'000, 8) == "1e-05");
        CHECK(python_float_repr(0, 4) == "0.0");
        CHECK(python_float_repr(-15'000, 4) == "-1.5");
        CHECK(python_json_dumps(j(R"({"a": [1, {"b": "台"}], "c": null})")) == R"({"a": [1, {"b": "台"}], "c": null})");
        CHECK(normalize_symbol(" smh ") == std::string("SMH"));
        CHECK(normalize_symbol("brk.b") == std::string("BRK.B"));
        CHECK_FALSE(normalize_symbol(".X").has_value());
        CHECK_FALSE(normalize_symbol("ABCDEFGHIJKLM").has_value());
        CHECK_THROWS_AS(parse_json("[[[[1]]]]", 3), CodecError);
        const std::string lone = std::string("\"\\") + "ud800\"";  // JSON "\ud800" (built to dodge UCN translation)
        CHECK_THROWS_AS(parse_json(lone), CodecError);                // lone surrogate (StrictModel parity)
    }
}

TEST_SUITE("m2.codec.models") {
    TEST_CASE("BotConfig: defaults, legacy upgrades, paused sync, constraints, encode/decode identity") {
        const auto b = bot_from_text(R"({"id": "b", "name": "n", "symbol": "QQQM", "execution_mode": "semi_auto",
            "budget_usd": 5000, "trailing_armed": true, "status": "paused", "unknown": 1,
            "tranches": [{"index": 1, "weight_pct": 100, "drop_pct": 0, "trigger_price": 270.12345,
                          "allocated_usd": 5000, "planned_shares": 18, "status": "pending_approval"}],
            "tp_tiers": [{"tier": 3, "label": "t", "sell_ratio_pct": 100, "status": "pending_approval"},
                         {"tier": 1, "label": "t1", "sell_ratio_pct": 50, "status": "pending_approval"}]})");
        CHECK(b.execution_mode == ExecutionMode::FullAuto);
        CHECK(b.is_paused);
        CHECK(b.tranches[0].status == core::TrancheStatus::Waiting);
        CHECK(b.tranches[0].trigger_price == px("270.1234"));  // half-even of "270.12345"
        CHECK(b.tp_tiers[0].status == core::TierStatus::Armed);
        CHECK(b.tp_tiers[1].status == core::TierStatus::Waiting);
        CHECK(b.tranche_weights.size() == 3U);  // model default list
        CHECK(b.slippage_limit_pct == core::Ratio::from_raw(30'000'000));
        CHECK(b.cycle_count == 1);
        const auto again = bot_from_text(bot_to_text(b));
        CHECK(bot_to_text(again) == bot_to_text(b));
        CHECK_THROWS_AS(bot_from_text(R"({"id": "b", "name": "n", "symbol": "X", "budget_usd": 0})"), CodecError);
        CHECK_THROWS_AS(bot_from_text(R"({"id": "b", "name": "n", "symbol": "X", "budget_usd": 0.00001})"), CodecError);
        CHECK_THROWS_AS(bot_from_text(R"({"id": "b", "name": "n", "symbol": "X"})"), CodecError);  // required
        CHECK_THROWS_AS(bot_from_text(R"({"id": "b", "name": "n", "symbol": "X", "budget_usd": 1, "status": "x"})"),
                        CodecError);
        CHECK_THROWS_AS(bot_from_text(R"({"id": "b", "name": "n", "symbol": "X", "budget_usd": 1, "is_paused": null})"),
                        CodecError);  // null only for Optional fields
        CHECK(bot_from_text(R"({"id": "b", "name": "n", "symbol": "X", "budget_usd": 1, "cycle_count": 3.0})").cycle_count == 3);
        CHECK_THROWS_AS(bot_from_text(R"({"id": "b", "name": "n", "symbol": "X", "budget_usd": 1, "cycle_count": 3.5})"),
                        CodecError);
    }
    TEST_CASE("CustomETF and constituents: symbol validator, round(weight, 2), bounds") {
        const auto e = custom_etf_from_text(R"({"id": "e", "ticker": " aix ", "name": "x",
            "constituents": [{"symbol": "nvda", "target_weight_pct": 33.335}, {"symbol": "AMD", "target_weight_pct": 2.675}],
            "base_prices": {"NVDA": 181.123456}, "slippage_limit_pct": 5})");
        CHECK(e.ticker == "AIX");
        CHECK(e.constituents[0].symbol == "NVDA");
        CHECK(e.constituents[0].target_weight_pct == core::Ratio::from_raw(3'334'000'000));  // Python round(33.335, 2) == 33.34
        CHECK(e.constituents[1].target_weight_pct == core::Ratio::from_raw(267'000'000));
        CHECK(e.base_prices.at("NVDA") == px("181.1235"));
        CHECK(e.theme_label == "自訂主題");
        CHECK_THROWS_AS(custom_etf_from_text(R"({"id": "e", "ticker": "A", "name": "x", "slippage_limit_pct": 5.01})"), CodecError);
        CHECK_THROWS_AS(custom_etf_from_text(R"({"id": "e", "ticker": "A", "name": "x", "base_nav": 0})"), CodecError);
        CHECK_THROWS_AS(custom_etf_from_text(R"({"id": "e", "ticker": "A", "name": "x",
            "constituents": [{"symbol": "N", "target_weight_pct": 0.001}]})"), CodecError);
        CHECK_THROWS_AS(custom_etf_from_text(R"({"id": "e", "ticker": "@@", "name": "x"})"), CodecError);
        CHECK(decode_constituent(j(R"({"symbol": "N", "target_weight_pct": 0})"), ConstituentKind::Bot, "c")
                  .target_weight_pct.is_zero());  // BotETFConstituent allows 0 %
        CHECK_THROWS_AS(decode_constituent(j(R"({"symbol": "N", "target_weight_pct": 1, "shares": -1})"), ConstituentKind::Bot, "c"),
                        CodecError);
    }
    TEST_CASE("OrderRecord / Compensation / Settings / Pools round trip and enum strictness") {
        const auto o = order_from_text(R"({"id": "o", "broker_order_id": "", "broker_type": "shioaji_tw_live", "symbol": "0050",
            "action": "SELL", "tif": "ATC", "quantity": 5, "limit_price": 195.35, "notional_usd": 976.75, "fee_usd": 1.39,
            "status": "needs_review", "created_at": "t", "last_fractional_qty": 0.123456789})");
        CHECK(o.tif == TifType::Atc);
        CHECK(o.last_fractional_qty == core::Ratio::from_raw(12'345'679));
        CHECK(order_to_text(order_from_text(order_to_text(o))) == order_to_text(o));
        CHECK_THROWS_AS(order_from_text(R"({"id": "o", "broker_order_id": "", "broker_type": "x", "symbol": "S", "action": "BUY",
            "quantity": 1, "limit_price": 1, "notional_usd": 1, "fee_usd": 0, "status": "filled", "created_at": "t"})"), CodecError);
        const auto c = comp_from_text(R"({"id": "c", "source": "spot", "symbol": "S", "action": "BUY", "leg_type": "spot",
            "quantity": 1, "original_trigger_price": 10, "reason": "r", "execution_mode": "semi_auto", "status": "resting_limit"})");
        CHECK(c.execution_mode == ExecutionMode::FullAuto);
        CHECK(c.status == core::CompStatus::RestingLimit);  // decoded verbatim; migration is explicit
        CHECK(c.queued_session == "pre_market");
        CHECK(comp_to_text(comp_from_text(comp_to_text(c))) == comp_to_text(c));
        const auto s = decode_settings(j(R"({"taf_fee_per_share_usd": 0.000166, "open_buffer_minutes": 5})"));
        CHECK(s.taf_fee_per_share_usd == core::Ratio::from_raw(16'600));  // 6-decimal rate kept exactly (Ratio)
        CHECK(s.open_buffer_minutes == 5);
        CHECK_THROWS_AS(decode_settings(j(R"({"open_buffer_minutes": 31})")), CodecError);
        CHECK_THROWS_AS(decode_settings(j(R"({"max_buy_gap_chase_pct": 0.09})")), CodecError);
        const auto merged = merge_settings(j(R"({"color_scheme": "tw", "kill_switch": true, "shioaji_api_key": "plain"})"),
                                           j(R"({"kill_switch": true, "account_label": "x", "color_scheme": "us"})"),
                                           core::BrokerType::ShioajiTwSim, {{"shioaji_secret_key", "s"}});
        CHECK(merged.color_scheme == ColorScheme::Tw);   // global field from the global dict only
        CHECK(merged.kill_switch);                       // account field from the account dict only
        CHECK(merged.shioaji_api_key == "plain");        // legacy plaintext (Python migrates it first)
        CHECK(merged.shioaji_secret_key == "s");
        CHECK(merged.shioaji_simulation);
        CHECK(merged.broker_type == core::BrokerType::ShioajiTwSim);
        const auto p = pools_from_text(R"({"version": 1, "emergency_cash_usd": 23127.004, "broker_cash_usd": 0,
            "sgov_parked_usd": 0, "skimmed_cash_pool_usd": 0})");
        CHECK_FALSE(p.balance_confirmed.has_value());
        CHECK(is_pools_unconfirmed(p, false));   // legacy untouched $23,127 placeholder
        CHECK_FALSE(is_pools_unconfirmed(p, true));
        CHECK(pools_to_text(pools_from_text(pools_to_text(p))) == pools_to_text(p));
        CHECK(default_pools_for_account(core::BrokerType::Ibkr).balance_confirmed == false);
        CHECK(default_pools_for_account(core::BrokerType::Paper).broker_cash_usd == core::Money::from_units(53'962));
    }
}
