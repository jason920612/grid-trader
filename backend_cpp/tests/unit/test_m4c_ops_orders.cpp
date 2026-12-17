// M4-C2 ops-orders: the create-bot preview (US / TW / custom-ETF basket, live 52W rule, validation), the manual spot
// order preview (FeeBreakdown, reservations, cash gate, max buyable, TW lot split / T+0 lock / MKT reserve, queued
// flag) and the manual-fill reversal (spot BUY / SELL, bot, refusals, re-entry) with the Phase 20 wording sweep.
#include "m4b_support.hpp"
#include "phase20_wording.hpp"

#include "engine/bot_lifecycle.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/previews.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "engine/spot_orders.hpp"

using namespace m4b;
using core::Action;
using core::OrderStatus;

namespace {

engine::PreviewBotRequest bot_req(const std::string& sym, const char* budget) {
    engine::PreviewBotRequest r;
    r.symbol = sym;
    r.budget_usd = money(budget);
    r.tranche_weights = {ratio("25"), ratio("31"), ratio("44")};
    r.buy_drops_pct = {ratio("0"), ratio("10"), ratio("20")};
    r.tp1_pct = ratio("18");
    r.tp2_pct = ratio("30");
    r.trailing_stop_pct = ratio("9");
    r.slippage_limit_pct = ratio("0.3");
    return r;
}

engine::ManualOrderRequest spot(const std::string& sym, Action a, std::int64_t qty, const char* limit,
                                storage::OrderKind k = storage::OrderKind::Lmt) {
    engine::ManualOrderRequest r;
    r.symbol = sym;
    r.action = a;
    r.quantity = Shares::of(qty);
    r.order_type = k;
    if (limit != nullptr) r.limit_price = px(limit);
    return r;
}

// JSON number -> fixed point (exact, via the shortest repr) for value checks.
Money jm(const engine::Json& v) { return Money::from_raw(storage::codec::number_to_raw(v, 4, {}, "test")); }
Px jp(const engine::Json& v) { return Px::from_raw(storage::codec::number_to_raw(v, 4, {}, "test")); }

std::vector<std::string> texts(const engine::Json& j) {
    std::vector<std::string> out;
    collect_strings(j, out);
    return out;
}

void check_wording(const std::vector<std::string>& t, const char* acct) {
    const auto bad = phase20::semantic_violations(t, acct);
    for (const auto& b : bad) MESSAGE(b);
    CHECK(bad.empty());
}

std::string make_etf(Env& e) {
    e.md->set_override("NVDA", px("100"));
    e.md->set_override("AVGO", px("200"));
    e.set_cash(money("100000"));
    engine::etf::CreateEtfRequest r;
    r.ticker = "AI-DUO";
    r.name = "AI 雙雄";
    r.constituents = {{"NVDA", ratio("50"), "", ""}, {"AVGO", ratio("50"), "", ""}};
    return engine::etf::create_custom_etf(*e.ctx, r)["id"].get<std::string>();
}

// An order the broker answered "unknown" (resolvable by the operator).
storage::OrderRecord unknown_order(Env& e, storage::OrderRecord d, engine::OrderOrigin origin = engine::OrderOrigin::Spot) {
    e.mock->results.push_back(result(broker::OrderOutcome::Unknown, "", "timeout"));
    const auto s = submit(e, std::move(d), origin);
    REQUIRE(s.kind == engine::SubmitKind::Unknown);
    return *e.ledger->get_order_by_id(s.order.id);
}

engine::Json mark_filled(Env& e, const std::string& id, const char* price, std::int64_t qty, const char* fee) {
    engine::ReviewRequest mf;
    mf.order_id = id;
    mf.action = engine::ReviewAction::MarkFilled;
    mf.fill_price = px(price);
    mf.filled_quantity = Shares::of(qty);
    mf.fee = money(fee);
    const auto current = e.ledger->get_order_by_id(id).value();
    mf.idempotency_key = (current.manual_fill_reversed ? "review-retry-" : "review-first-") + id;
    if (current.manual_fill_reversed) mf.expected_revision = engine::review_revision(current);
    return engine::resolve_review_order(*e.ctx, mf);
}

}  // namespace

TEST_SUITE("m4c.ops_orders") {
    TEST_CASE("preview_bot US paper: exact plan / fees / blended cost / immediate T1, Python key order, validation") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        auto r = bot_req("SMH", "10000");
        r.reference_high = px("120");
        const auto j = engine::preview_bot(*e.ctx, r);
        REQUIRE(j.size() == 13);
        CHECK(j.begin().key() == "immediate_tranches");
        CHECK(std::prev(j.end()).key() == "tp_preview_all_filled");
        CHECK(j["immediate_tranches"] == engine::Json::array({1}));
        CHECK(jm(j["immediate_cost_usd"]) == money("2401.92"));  // 24 x 100 x 1.0008
        CHECK(j["untradable_reason"] == "");
        CHECK(jp(j["current_price"]) == px("100"));
        CHECK(jp(j["reference_high"]) == px("120"));
        REQUIRE(j["tranches"].size() == 3);
        CHECK(jp(j["tranches"][1]["trigger_price"]) == px("90"));
        CHECK(j["tranches"][0]["planned_shares"] == 24);
        CHECK(j["tranches"][1]["planned_shares"] == 34);
        CHECK(j["tranches"][2]["planned_shares"] == 54);
        CHECK(j["total_planned_shares"] == 112);
        CHECK(jm(j["total_deployed_usd"]) == money("9780"));
        CHECK(jm(j["total_estimated_fee_usd"]) == money("7.82"));  // round(9780 x 0.0008, 2)
        CHECK(jm(j["leftover_cash_usd"]) == money("212.18"));
        CHECK(jp(j["blended_avg_cost_all_filled"]) == px("87.32"));  // 9780 / 112 = 87.3214...
        CHECK(jp(j["tp_preview_after_t1"][0]["target_price"]) == px("118"));
        CHECK(j["tp_preview_all_filled"][2]["planned_shares"] == 38);  // 112 -> 37 / 37 / 38
        check_wording(texts(j), "paper");
        // a budget below one share per batch: preview still answers, with the untradable reason
        auto tiny = bot_req("SMH", "50");
        const auto t = engine::preview_bot(*e.ctx, tiny);
        CHECK(t["untradable_reason"] == "預算不足以買進任何一批（每批皆不足 1 股），請提高總投入額度");
        // validation (ValueError -> EngineError)
        auto bad = bot_req("SMH", "1000");
        bad.buy_drops_pct.pop_back();
        CHECK_THROWS_WITH_AS(engine::preview_bot(*e.ctx, bad), "分批權重與下跌觸發百分比數量必須一致且至少 1 批", engine::EngineError);
        bad = bot_req("SMH", "1000");
        bad.tranche_weights = {Ratio{}, Ratio{}, Ratio{}};
        CHECK_THROWS_AS(engine::preview_bot(*e.ctx, bad), engine::EngineError);
        CHECK_THROWS_AS(engine::preview_bot(*e.ctx, bot_req("2330", "1000")), engine::EngineError);  // TW code on a US account
        CHECK(e.events.empty());  // read only
    }

    TEST_CASE("preview_bot broker account: DeepDip ignores non-live 52W high; SwingHigh requires live 52W or reference_high") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        set_quote(e, "SMH", "100");
        e.mock->full_quotes["SMH"].high_52w_is_live = false;
        // CRO-P1-04: DeepDip anchors to current_price and must NOT be blocked by a missing 52W high (never uses static fallback 200).
        const auto dd = engine::preview_bot(*e.ctx, bot_req("SMH", "10000"));
        CHECK(jp(dd["current_price"]) == px("100"));
        CHECK(jp(dd["reference_high"]) == px("100"));
        CHECK(jp(dd["tranches"][0]["trigger_price"]) == px("100"));
        // SwingHigh DOES require a real 52W high unless the user supplies reference_high explicitly, with plain Chinese guidance.
        auto sw = bot_req("SMH", "10000");
        sw.anchor_mode = storage::AnchorMode::SwingHigh;
        try {
            (void)engine::preview_bot(*e.ctx, sw);
            FAIL("expected EngineError");
        } catch (const engine::EngineError& ex) {
            const std::string m = ex.what();
            CHECK(m.find("52 週高點") != std::string::npos);
            CHECK(m.find("high_52w_is_live") == std::string::npos);
            CHECK(m.find("source=") == std::string::npos);
        }
        sw.reference_high = px("150");
        sw.current_price = px("95");
        const auto j = engine::preview_bot(*e.ctx, sw);
        CHECK(jp(j["current_price"]) == px("95"));
        CHECK(jp(j["reference_high"]) == px("150"));
        CHECK(jp(j["tranches"][0]["trigger_price"]) == px("150"));
        e.mock->full_quotes["SMH"].high_52w_is_live = true;
        auto sw_live = bot_req("SMH", "10000");
        sw_live.anchor_mode = storage::AnchorMode::SwingHigh;
        CHECK(jp(engine::preview_bot(*e.ctx, sw_live)["reference_high"]) == px("200"));
    }

    TEST_CASE("preview_bot TW paper: tick-ladder triggers, TW fee rate, TW wording") {
        Env e(core::BrokerType::PaperTw, tpe("2026-12-07", 10), true);
        e.md->set_override("2330", px("1015"));
        auto r = bot_req("2330", "1000000");
        r.reference_high = px("1200");
        const auto j = engine::preview_bot(*e.ctx, r);
        engine::calc::PreviewInput in;
        in.plan.budget = r.budget_usd;
        in.plan.tranche_weights = r.tranche_weights;
        in.plan.buy_drops_pct = r.buy_drops_pct;
        in.plan.reference_high = px("1200");
        in.plan.current_price = px("1015");
        in.plan.fee_rate = ratio("0.000285");  // 0.1425 % x 0.2
        in.plan.market = core::Market::TW;
        in.plan.symbol = "2330";
        in.tp1_pct = r.tp1_pct;
        in.tp2_pct = r.tp2_pct;
        in.trailing_stop_pct = r.trailing_stop_pct;
        const auto p = engine::calc::estimate_preview(in);
        for (std::size_t i = 0; i < 3; ++i) {
            CHECK(jp(j["tranches"][i]["trigger_price"]) == p.tranches[i].trigger_price);
            CHECK(j["tranches"][i]["planned_shares"] == p.tranches[i].planned_shares.count());
        }
        CHECK(jp(j["tranches"][1]["trigger_price"]) == px("913"));  // 1015 x 0.9 = 913.5 -> tick 1 floor
        CHECK(jp(j["tranches"][2]["trigger_price"]) == px("812"));
        CHECK(jm(j["total_estimated_fee_usd"]) == p.total_estimated_fee);
        CHECK(jp(j["blended_avg_cost_all_filled"]) == p.blended_avg_cost_all_filled);
        check_wording(texts(j), "paper_tw");
        CHECK_THROWS_AS(engine::preview_bot(*e.ctx, bot_req("SMH", "1000")), engine::EngineError);  // US symbol on TW
    }

    TEST_CASE("preview_bot custom-ETF basket: legs per batch, NAV blended cost, budget shortfall, NAV override") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        const std::string id = make_etf(e);
        auto r = bot_req("", "20000");
        r.custom_etf_id = id;
        r.reference_high = px("100");
        const auto j = engine::preview_bot(*e.ctx, r);
        CHECK(j.begin().key() == "is_custom_etf");
        CHECK(j["etf_ticker"] == "AI-DUO");
        CHECK(j["budget_sufficient"] == true);
        CHECK(j["untradable_reason"] == "");
        CHECK(jp(j["current_price"]) == px("100"));
        CHECK(j["immediate_tranches"] == engine::Json::array({1}));
        REQUIRE(j["tranches"].size() == 3);
        Money deployed;
        std::int64_t total = 0;
        for (const auto& t : j["tranches"]) {
            REQUIRE(t["etf_legs"].size() == 2);
            for (const auto& l : t["etf_legs"]) {
                CHECK(l["planned_shares"].get<std::int64_t>() >= 1);
                deployed = deployed + core::notional(jp(l["est_price"]), Shares::of(l["planned_shares"].get<std::int64_t>()));
            }
            total += t["planned_shares"].get<std::int64_t>();
        }
        CHECK(jm(j["total_deployed_usd"]) == engine::r2(deployed));
        CHECK(j["total_planned_shares"] == total);
        CHECK(jp(j["blended_avg_cost_all_filled"]).is_positive());
        CHECK(jp(j["blended_avg_cost_all_filled"]) <= px("100"));
        CHECK(j["tp_preview_after_t1"][0]["label"].get<std::string>().find("停利再平衡") != std::string::npos);
        // NAV override 90: constituent prices scale with it
        r.current_price = px("90");
        const auto o = engine::preview_bot(*e.ctx, r);
        CHECK(jp(o["current_price"]) == px("90"));
        CHECK(jp(o["tranches"][0]["etf_legs"][0]["est_price"]) == px("90"));
        // too small: every batch must buy >= 1 share of each constituent
        r.current_price.reset();
        r.budget_usd = money("300");
        const auto s = engine::preview_bot(*e.ctx, r);
        CHECK(s["budget_sufficient"] == false);
        CHECK(jm(s["min_budget_usd"]).is_positive());
        CHECK_FALSE(s["budget_shortfalls"].empty());
        const std::string why = s["untradable_reason"].get<std::string>();
        CHECK(why.rfind("預算不足：自組 ETF AI-DUO 每一批的每檔成分股都必須至少買得到 1 股", 0) == 0);
        check_wording(texts(s), "paper");
        r.custom_etf_id = "etf-missing";
        CHECK_THROWS_AS(engine::preview_bot(*e.ctx, r), engine::EngineError);
    }

    TEST_CASE("preview_spot_order US: FeeBreakdown, exact rounding, max buyable, cash gate, SELL PnL, overflow warning") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("10000"));
        auto j = engine::preview_spot_order(*e.ctx, spot("SMH", Action::Buy, 10, "100.004"));
        REQUIRE(j.size() == 26);  // Python dict keys (+ active_bots_reserve_usd, protect_active_bot_reserve, buy_cash_reserve_usd)
        CHECK(j.contains("buy_cash_reserve_usd"));
        CHECK(j.begin().key() == "symbol");
        CHECK(std::prev(j.end()).key() == "max_buyable_shares");
        CHECK(jm(j["active_bots_reserve_usd"]).is_zero());
        CHECK(j["protect_active_bot_reserve"] == true);
        CHECK(j["quote"]["symbol"] == "SMH");
        CHECK(j["quote"].size() == 19);
        const auto& f = j["fees"];
        REQUIRE(f.size() == 22);
        CHECK(f["action"] == "BUY");
        CHECK(jp(f["unit_price"]) == px("100"));  // US round(px, 2)
        CHECK(jm(f["gross_order_value_usd"]) == money("1000"));
        CHECK(jm(f["commission_usd"]) == money("0.8"));
        CHECK(jm(f["net_settlement_usd"]) == money("1000.8"));
        CHECK(jm(f["cash_delta_usd"]) == money("-1000.8"));
        CHECK(f["currency"] == "USD");
        CHECK(f["tw_legs"].empty());
        CHECK(f["tw_lot_strategy"].is_null());
        CHECK(f["warning"].is_null());
        CHECK(j["sufficient_funds"] == true);
        CHECK(j["anti_default_block_code"] == "");
        CHECK(jm(j["effective_required_usd"]) == money("1000.8"));
        CHECK(jm(j["remaining_cash_after_usd"]) == money("8999.2"));
        CHECK(j["max_buyable_shares"] == 99);  // 100 x 100.08 > 10,000
        CHECK(j["estimated_realized_pnl_usd"].is_null());
        // exact cent rounding of the commission: 7 x 33.33 = 233.31 x 0.08 % = 0.186648 -> 0.19
        e.md->set_override("XYZ", px("33.33"));
        CHECK(jm(engine::preview_spot_order(*e.ctx, spot("XYZ", Action::Buy, 7, "33.33"))["fees"]["commission_usd"]) == money("0.19"));
        // the full breakdown agrees with the engine's own fee quote
        const auto q = e.ctx->calc_fees(Action::Buy, Shares::of(10), px("100"), "SMH");
        CHECK(jm(f["total_fees_usd"]) == q.total_fees);
        // insufficient cash (paper anti-default gate, read only - no alert)
        j = engine::preview_spot_order(*e.ctx, spot("SMH", Action::Buy, 200, "100"));
        CHECK(j["sufficient_funds"] == false);
        CHECK(j["anti_default_block_code"] == "insufficient_cash");
        CHECK(j["anti_default_block_reason"].get<std::string>().find("模擬交割戶自由可用美元不足") != std::string::npos);
        CHECK(j["max_buyable_shares"] == 99);
        CHECK(e.notified.empty());
        check_wording(texts(j), "paper");
        // MKT BUY on a US account is priced at the quote
        j = engine::preview_spot_order(*e.ctx, spot("SMH", Action::Buy, 1, nullptr, storage::OrderKind::Mkt));
        CHECK(jp(j["fees"]["unit_price"]) == px("100"));
        // SELL: no shares -> insufficient; a manual position -> estimated realized PnL (TAF ceil to the cent)
        j = engine::preview_spot_order(*e.ctx, spot("SMH", Action::Sell, 10, "100"));
        CHECK(j["sufficient_shares"] == false);
        CHECK(j["held_shares"] == 0);
        storage::ManualPosition pos;
        pos.symbol = "SMH";
        pos.shares = Shares::of(20);
        pos.avg_cost = px("90");
        pos.total_cost_basis = money("1800");
        e.ledger->save_manual_position(pos, e.ctx->now_iso());
        j = engine::preview_spot_order(*e.ctx, spot("SMH", Action::Sell, 10, "100"));
        CHECK(j["sufficient_shares"] == true);
        CHECK(j["held_shares"] == 20);
        CHECK(jm(j["fees"]["taf_fee_usd"]) == money("0.01"));
        CHECK(jm(j["fees"]["net_settlement_usd"]) == money("999.19"));
        CHECK(jm(j["estimated_realized_pnl_usd"]) == money("99.19"));
        CHECK(jp(j["held_avg_cost"]) == px("90"));
        CHECK(j["anti_default_block_code"] == "");
        CHECK(j["broker_available_cash_usd"].is_null());
        // monthly promo quota overflow: the tiered commission and the warning
        e.settings.monthly_fee_cap_usd = money("500");
        j = engine::preview_spot_order(*e.ctx, spot("SMH", Action::Buy, 10, "100"));
        CHECK(j["fees"]["is_overflow_rate"] == true);
        CHECK(jm(j["fees"]["commission_usd"]) == money("5.4"));  // 500 x 0.08 % + 500 x 1 %
        CHECK(j["fees"]["warning"].get<std::string>().find("超出 0.08% 優惠費率月額度上限 $500") != std::string::npos);
        check_wording(texts(j), "paper");
        CHECK(e.events.empty());
    }

    TEST_CASE("preview_spot_order TW: lot + odd split fees, MKT reserve (limit-up / queued), T+0 lock, ATC refused") {
        Env e(core::BrokerType::PaperTw, tpe("2026-12-07", 10), true);
        e.md->set_override("2330", px("600"));
        e.set_cash(money("1000000"));
        auto j = engine::preview_spot_order(*e.ctx, spot("2330", Action::Buy, 1500, "600.4"));
        const auto& f = j["fees"];
        CHECK(jp(f["unit_price"]) == px("600"));  // tick 1 in 500-1000, BUY snapped down
        CHECK(f["currency"] == "TWD");
        CHECK(f["tw_lot_strategy"] == "common_plus_odd");
        CHECK(f["tw_lot_summary_zh"].get<std::string>().rfind("整股＋零股一次送齊（", 0) == 0);
        REQUIRE(f["tw_legs"].size() == 2);
        CHECK(f["tw_legs"][0]["order_lot"] == "Common");
        CHECK(f["tw_legs"][1]["order_lot"] == "IntradayOdd");
        CHECK(jm(f["tw_legs"][0]["commission_twd"]) == money("171"));  // floor(600,000 x 0.0285 %)
        CHECK(jm(f["tw_legs"][1]["commission_twd"]) == money("85"));   // floor(85.5)
        CHECK(jm(f["net_settlement_usd"]) == money("900256"));
        CHECK(jp(f["applied_fee_rate_pct"]) == px("0.0284"));
        CHECK(jm(f["tax_usd"]) == Money{});
        CHECK(jm(j["effective_required_usd"]) == money("901282"));  // 855 + 427 before monthly rebates
        CHECK(jm(j["remaining_cash_after_usd"]) == money("98718"));
        CHECK(j["max_buyable_shares"] == 1664);  // 998,400 + 855 + 567 fits, another share does not
        check_wording(texts(j), "paper_tw");
        // in session a TW MKT BUY needs today's contract limit-up: the paper rig has none -> refused (fail closed)
        CHECK_THROWS_WITH_AS(engine::preview_spot_order(*e.ctx, spot("2330", Action::Buy, 1000, nullptr, storage::OrderKind::Mkt)),
                             "無法取得 2330 今日合約漲停價（無漲跌幅限制或合約尚未更新），台股市價買單無法安全圈存資金，請改用限價單",
                             engine::EngineError);
        // queued for the open: reserved at the order's own gap-chase bound 600 x 1.02 x 1.003 = 613.836 -> 614
        auto mq = spot("2330", Action::Buy, 1000, nullptr, storage::OrderKind::Mkt);
        mq.queue_for_open = true;
        j = engine::preview_spot_order(*e.ctx, mq);
        CHECK(jp(j["fees"]["unit_price"]) == px("614"));
        CHECK(j["fees"]["tw_lot_strategy"] == "single_common");
        // shares bought today are T+0 locked: not "insufficient", deferred to the next trading day
        const auto placed = engine::place_spot_order(*e.ctx, *e.gw, spot("2330", Action::Buy, 100, "600"));
        REQUIRE(e.ledger->get_manual_position("2330"));
        j = engine::preview_spot_order(*e.ctx, spot("2330", Action::Sell, 100, "600"));
        CHECK(j["total_held_shares"] == 100);
        CHECK(j["t0_locked_shares"] == 100);
        CHECK(j["held_shares"] == 0);
        CHECK(j["sufficient_shares_now"] == false);
        CHECK(j["t1_deferred_quantity"] == 100);
        CHECK(j["sufficient_shares"] == true);
        CHECK(jm(j["fees"]["tax_usd"]) == money("180"));  // floor(60,000 x 0.3 %)
        CHECK(j["fees"]["tw_lot_strategy"] == "single_odd");
        check_wording(texts(j), "paper_tw");
        auto atc = spot("2330", Action::Buy, 1000, "600");
        atc.tif = storage::TifType::Atc;
        CHECK_THROWS_AS(engine::preview_spot_order(*e.ctx, atc), engine::EngineError);
        (void)placed;
    }

    TEST_CASE("reverse_manual_fill spot BUY: cash / position / fills restored, re-entry works, double reverse refused") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("100000"));
        const auto o = unknown_order(e, draft("SMH", Action::Buy, 10, "95"));
        e.clock.set_utc_ms(ny("2026-12-07", 11, 5));
        CHECK(mark_filled(e, o.id, "94.5", 10, "1.00")["ok"] == true);
        CHECK(e.ctx->pools().broker_cash_usd == money("99054"));
        REQUIRE(e.ledger->get_manual_position("SMH"));
        const auto filled = *e.ledger->get_order_by_id(o.id);
        const auto snap = storage::codec::parse_json(*filled.manual_fill_snapshot_json);
        CHECK(snap["version"] == 3);
        CHECK(snap["post_order"]["filled_quantity"] == 10);
        CHECK(snap["pre_manual_pos_json"].is_null());
        CHECK(snap["post_manual_pos_json"]["shares"] == 10);
        CHECK(filled.manual_fill_snapshot_json->find("\"version\": 3, ") != std::string::npos);  // json.dumps layout
        // a non-manual order is refused (on an unrelated symbol so SMH has no post-mark open order)
        e.mock->quotes["NVDA"] = px("100");
        const auto plain = submit(e, draft("NVDA", Action::Buy, 1, "90"));
        CHECK_THROWS_WITH_AS(engine::reverse_manual_fill(*e.ctx, plain.order.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(plain.order.id))), "此委託並非人工補登成交，禁止執行人工沖銷", engine::EngineError);
        CHECK_THROWS_WITH_AS(engine::reverse_manual_fill(*e.ctx, "ord-none", "", {}), "找不到該筆委託單", engine::EngineError);
        const auto res = engine::reverse_manual_fill(*e.ctx, o.id, "輸入錯誤", engine::review_revision(*e.ctx->db().get_order_by_id(o.id)));
        CHECK(res["ok"] == true);
        CHECK(res["order"]["status"] == "needs_review");
        CHECK(jm(res["pools"]["broker_cash_usd"]) == money("100000"));
        CHECK(e.ctx->pools().broker_cash_usd == money("100000"));
        CHECK_FALSE(e.ledger->get_manual_position("SMH"));
        const auto rev = *e.ledger->get_order_by_id(o.id);
        CHECK(rev.status == OrderStatus::NeedsReview);
        CHECK(rev.filled_quantity == Shares{});
        CHECK(rev.booked_fee_usd == Money{});
        CHECK(rev.manual_fill_reversed);
        CHECK_FALSE(rev.manually_filled);
        CHECK_FALSE(rev.manual_fill_snapshot_json.has_value());
        CHECK(rev.note.find("已執行人工補登沖銷(-10股)：輸入錯誤") != std::string::npos);
        CHECK(e.ledger->list_order_fills(o.id).empty());
        CHECK(e.saw("order_resolved"));
        CHECK_THROWS_WITH_AS(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))), "此筆人工補登成交已執行過沖銷，不可重複沖銷", engine::EngineError);
        // the reviewed order can be booked again (the fill rows above the pre-fill quantity were removed)
        REQUIRE(mark_filled(e, o.id, "94", 10, "1.00")["ok"] == true);
        REQUIRE(e.ledger->get_manual_position("SMH"));
        CHECK(e.ledger->get_manual_position("SMH")->shares == Shares::of(10));
        CHECK(e.ctx->pools().broker_cash_usd == money("99059"));
    }

    TEST_CASE("reverse_manual_fill spot SELL: position + realized PnL compensated; later position change refused") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("1000"));
        storage::ManualPosition pos;
        pos.symbol = "SMH";
        pos.shares = Shares::of(20);
        pos.avg_cost = px("90");
        pos.total_cost_basis = money("1800");
        e.ledger->save_manual_position(pos, e.ctx->now_iso());
        const auto o = unknown_order(e, draft("SMH", Action::Sell, 10, "100"));
        e.clock.set_utc_ms(ny("2026-12-07", 11, 5));
        CHECK(mark_filled(e, o.id, "100", 10, "1.00")["ok"] == true);
        CHECK(e.ledger->get_manual_position("SMH")->shares == Shares::of(10));
        const Money pnl = e.ledger->total_manual_realized_pnl();
        CHECK(pnl.is_positive());
        // someone changed the position afterwards: refused, nothing written
        auto moved = *e.ledger->get_manual_position("SMH");
        moved.shares = Shares::of(11);
        e.ledger->save_manual_position(moved, e.ctx->now_iso());
        CHECK_THROWS_WITH_AS(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))), "手動現股持倉在人工補登後已有後續成交異動，禁止自動沖銷，請人工核對庫存與帳本",
                             engine::EngineError);
        CHECK(e.ledger->get_order_by_id(o.id)->manually_filled);
        moved.shares = Shares::of(10);
        e.ledger->save_manual_position(moved, e.ctx->now_iso());
        const Money cash_after_fill = e.ctx->pools().broker_cash_usd;
        CHECK(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id)))["ok"] == true);
        const auto back = *e.ledger->get_manual_position("SMH");
        CHECK(back.shares == Shares::of(20));
        CHECK(back.avg_cost == px("90"));
        CHECK(back.total_cost_basis == money("1800"));
        CHECK(e.ledger->total_manual_realized_pnl() == Money{});
        CHECK(e.ctx->pools().broker_cash_usd == money("1000"));
        CHECK(cash_after_fill - e.ctx->pools().broker_cash_usd == money("999"));  // 1,000 - the operator fee 1.00 (replaces the total)
    }

    TEST_CASE("reverse_manual_fill bot order: dynamic bot state restored, later bot changes refused, wording") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        set_quote(e, "SMH", "100");
        e.set_cash(money("100000"));
        engine::CreateBotRequest cr;
        cr.symbol = "SMH";
        cr.budget_usd = money("5000");
        cr.reference_high = px("150");
        const auto bot0 = engine::create_bot(*e.ctx, *e.gw, cr).bot;
        auto d = draft("SMH", Action::Buy, 5, "100");
        d.bot_id = bot0.id;
        d.bot_name = bot0.name;
        d.leg_type = storage::LegType::ManualBot;
        d.cycle_count = bot0.cycle_count;
        const auto o = unknown_order(e, d, engine::OrderOrigin::ManualBot);
        e.clock.set_utc_ms(ny("2026-12-07", 11, 5));
        CHECK(mark_filled(e, o.id, "99", 5, "1.00")["ok"] == true);
        auto bot = *e.ledger->get_bot(bot0.id);
        CHECK(bot.total_shares == Shares::of(5));
        const auto snap = storage::codec::parse_json(*e.ledger->get_order_by_id(o.id)->manual_fill_snapshot_json);
        CHECK(snap["pre_bot_json"]["total_shares"] == 0);
        CHECK(snap["post_bot_json"]["total_shares"] == 5);
        // a later change of the bot's books blocks the reversal
        bot.fees_paid_usd = bot.fees_paid_usd + money("1");
        e.ledger->save_bot(bot, e.ctx->now_iso());
        try {
            (void)engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id)));
            FAIL("expected EngineError");
        } catch (const engine::EngineError& ex) {
            CHECK(std::string(ex.what()) == "機器人在人工補登後已有後續異動（累計手續費已變更），禁止自動沖銷，請人工核對持倉與帳本");
        }
        bot.fees_paid_usd = bot.fees_paid_usd - money("1");
        bot.name = "改名後的機器人";  // a user config edit is never overwritten
        e.ledger->save_bot(bot, e.ctx->now_iso());
        const auto res = engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id)));
        CHECK(res["ok"] == true);
        bot = *e.ledger->get_bot(bot0.id);
        CHECK(bot.total_shares == Shares{});
        CHECK(bot.total_cost_basis == Money{});
        CHECK(bot.fees_paid_usd == bot0.fees_paid_usd);
        CHECK(bot.name == "改名後的機器人");
        CHECK(bot.status == core::BotStatus::Monitoring);
        CHECK(e.ctx->pools().broker_cash_usd == money("100000"));
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::NeedsReview);
        std::vector<std::string> t;
        collect_strings(res["order"]["note"], t);
        check_wording(t, "shioaji_sim");
    }
}
