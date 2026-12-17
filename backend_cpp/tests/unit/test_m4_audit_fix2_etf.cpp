// M4-Fix-2 red-team audit wave 2, ETF group (P1-23: custom-ETF bot holdings had no user-initiated exit) - every case
// fails on the pre-fix code (manual-order refused "請改用 ETF 籃子委託", close_bot refused, delete-with-transfer threw
// the M4-B placeholder):
//   manual SELL   etf_bot.py _manual_etf_sell: 100 % goes sell-only first (buy_paused), one manual_bot SELL order per
//                 constituent for exactly its free shares through OrderGateway; the full fills empty the bot and start
//                 its next cycle; the same key replays (no second order); a partial ratio / share count is a
//                 rebalancing sell; overselling, an empty bot and an all-in-flight bot are refused
//   gates         kill switch (nothing placed, "整籃委託均未送出"), TW T+0 lock (today's constituent buys are not
//                 sellable), paused bot refuses a manual BUY
//   close         close_bot of an ETF bot pauses it and sells every constituent; off-hours / single-limit refused
//                 BEFORE anything is paused
//   delete        no transfer -> Python's ETF refusal text listing each held constituent; an unconfirmed cancel
//                 blocks; ?transfer_shares_to_manual moves each constituent's shares + cost basis (avg 2 dp, realized
//                 kept, merged into an existing manual position) and deletes the bot in ONE transaction - a failure
//                 on the second constituent leaves nothing half-applied
//   HTTP          real AppServer (paper): manual-order BUY budget / SELL ratio / SELL all / replay / delete-transfer
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"

#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/bot_rules.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_exit.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"

using namespace m4b;
namespace etf = gt::engine::etf;

namespace {

std::string make_etf(Env& e, const char* a, const char* pa, const char* b, const char* pb) {
    set_quote(e, a, pa);
    set_quote(e, b, pb);
    e.set_cash(money("5000000"));
    etf::CreateEtfRequest r;
    r.ticker = core::market_of(e.settings.broker_type) == core::Market::TW ? "TW-AI" : "AI-DUO";
    r.name = "雙成分測試籃子";
    r.constituents = {{a, ratio("50"), "", ""}, {b, ratio("50"), "", ""}};
    return etf::create_custom_etf(*e.ctx, r)["id"].get<std::string>();
}

storage::BotConfig make_bot(Env& e, const std::string& etf_id) {
    engine::CreateBotRequest req;
    req.custom_etf_id = etf_id;
    req.budget_usd = money("20000");
    req.reference_high = px("100");
    req.buy_drops_pct = {ratio("0"), ratio("10"), ratio("20")};  // T1 at NAV 100: the basket goes out on the first tick
    return engine::create_bot(*e.ctx, *e.gw, req).bot;
}

void report(Env& e, const storage::OrderRecord& o, broker::TradeStatus st, std::int64_t filled) {
    broker::BrokerTradeStatus u;
    u.broker_order_id = o.broker_order_id;
    u.symbol = o.symbol;
    u.action = o.action;
    u.has_action = true;
    u.order_datetime_ms = e.clock.now_utc_ms();
    u.status = st;
    u.order_qty = o.quantity;
    u.filled_qty = Shares::of(filled);
    if (filled > 0) {
        u.avg_fill_price = o.limit_price;
        u.deals_qty = Shares::of(filled);
        u.exact_cum_gross = core::notional(o.limit_price, Shares::of(filled));
    }
    e.mock->set_status(o.broker_order_id, st, o.quantity.count(), filled, u.avg_fill_price, o.symbol, o.action);
    (void)engine::process_single_order_update(*e.ctx, u);
}

void fill_all_open(Env& e) {
    for (const auto& o : e.ledger->list_open_orders()) report(e, o, broker::TradeStatus::Filled, o.quantity.count());
}

// A mock-broker ETF bot whose T1 basket is completely filled: NVDA / AVGO constituent shares held.
storage::BotConfig holding_etf_bot(Env& e) {
    const std::string id = make_etf(e, "NVDA", "100", "AVGO", "200");
    const auto bot0 = make_bot(e, id);
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot0.id);
    REQUIRE(e.mock->place_calls == 2);
    fill_all_open(e);
    auto bot = *e.ledger->get_bot(bot0.id);
    REQUIRE(bot.total_shares.is_positive());
    return bot;
}

Shares held(const storage::BotConfig& b, const std::string& sym) {
    for (const auto& c : b.etf_constituents) {
        if (c.symbol == sym) return c.shares;
    }
    return Shares{};
}

const storage::EtfConstituent& row(const storage::BotConfig& b, const std::string& sym) {
    for (const auto& c : b.etf_constituents) {
        if (c.symbol == sym) return c;
    }
    throw std::runtime_error("no row " + sym);
}

std::vector<broker::BrokerOrderRequest> placed_since(Env& e, std::size_t from) {
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    return {e.mock->placed.begin() + static_cast<std::ptrdiff_t>(from), e.mock->placed.end()};
}

std::string what_of(const std::function<void()>& fn) {
    try {
        fn();
    } catch (const std::exception& ex) {
        return ex.what();
    }
    return {};
}

bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST_SUITE("m4.fix2.etf") {
    TEST_CASE("P1-23 manual SELL all: sell-only first, one SELL per constituent for its free shares, replay, next cycle") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        const auto bot = holding_etf_bot(e);
        const Shares nv = held(bot, "NVDA"), av = held(bot, "AVGO");
        const std::int64_t cycle0 = bot.cycle_count;
        const std::size_t before = e.mock->placed.size();
        const engine::Json res =
            etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, std::nullopt, std::nullopt, std::nullopt, "exit-key-1");
        CHECK(res["etf_basket"] == true);
        CHECK(res["event"] == "etf_bot_basket_sent");
        CHECK(res["action"] == "SELL");
        CHECK(res["title"] == "手動全部賣出");
        REQUIRE(res["legs"].size() == 2);
        const auto sent = placed_since(e, before);
        REQUIRE(sent.size() == 2);
        std::map<std::string, Shares> by_sym;
        for (const auto& r : sent) {
            CHECK(r.action == core::Action::Sell);
            CHECK(r.limit_price.has_value());
            by_sym[r.symbol.value()] = r.quantity;
        }
        CHECK(by_sym["NVDA"] == nv);  // every free share of every constituent
        CHECK(by_sym["AVGO"] == av);
        for (const auto& o : e.ledger->list_open_orders()) {
            CHECK(o.leg_type == storage::LegType::ManualBot);
            CHECK(o.custom_etf_id == bot.custom_etf_id);
            CHECK(o.idempotency_key.value_or("").rfind("exit-key-1|" + o.symbol + "|", 0) == 0);
        }
        CHECK(e.ledger->get_bot(bot.id)->buy_paused);  // sell-only: nothing re-buys while the exit works
        // the same key replays the constituent orders, never a second basket
        const engine::Json again =
            etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, std::nullopt, std::nullopt, std::nullopt, "exit-key-1");
        CHECK(again["idempotent_replay"] == true);
        CHECK(e.mock->placed.size() == before + 2);
        // a second exit while every share is already in a working sell: nothing sellable
        CHECK(has(what_of([&] {
                      (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, *e.ledger->get_bot(bot.id), core::Action::Sell, std::nullopt,
                                                            ratio("50"), std::nullopt, "exit-key-2");
                  }),
                  "目前沒有可賣股數"));
        CHECK(e.mock->placed.size() == before + 2);
        fill_all_open(e);
        const auto done = *e.ledger->get_bot(bot.id);
        CHECK(done.total_shares == Shares{});
        CHECK(done.cycle_count == cycle0 + 1);  // full exit -> the basket's next cycle (fills_etf start_next_cycle)
        CHECK(e.ctx->pools().broker_cash_usd > money("4990000"));  // proceeds booked back
        // an empty bot cannot sell
        CHECK(has(what_of([&] {
                      (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, done, core::Action::Sell, std::nullopt, std::nullopt, std::nullopt,
                                                            "exit-key-3");
                  }),
                  "目前持倉為 0，無法賣出"));
        CHECK(wording_violations(event_texts(e.events), core::Market::US).empty());
    }

    TEST_CASE("P1-23 manual SELL partial: ratio / share count are rebalancing sells; oversell refused; kill switch sends nothing") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        const auto bot = holding_etf_bot(e);
        const Shares total = bot.total_shares;
        CHECK(has(what_of([&] {
                      (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, total.count() + 1, std::nullopt,
                                                            std::nullopt, "p-key-0");
                  }),
                  "禁止超賣"));
        SUBCASE("kill switch") {
            e.settings.kill_switch = true;
            const std::size_t before = e.mock->placed.size();
            CHECK(has(what_of([&] {
                          (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, std::nullopt, ratio("50"), std::nullopt,
                                                                "p-key-k");
                      }),
                      "整籃委託均未送出"));
            CHECK(e.mock->placed.size() == before);
        }
        SUBCASE("50 percent") {
            const std::size_t before = e.mock->placed.size();
            const engine::Json res =
                etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, std::nullopt, ratio("50"), std::nullopt, "p-key-1");
            CHECK(res["title"] == "手動賣出 50%");
            Shares sold;
            for (const auto& r : placed_since(e, before)) sold = sold + r.quantity;
            CHECK(sold.is_positive());
            CHECK(sold < total);  // a partial exit never closes the whole basket
            CHECK_FALSE(e.ledger->get_bot(bot.id)->buy_paused);  // only a 100 % exit goes sell-only
        }
        SUBCASE("share count") {
            const std::size_t before = e.mock->placed.size();
            const engine::Json res =
                etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, total.count() / 2, std::nullopt, std::nullopt, "p-key-2");
            CHECK(has(res["title"].get<std::string>(), "手動賣出 "));
            CHECK_FALSE(placed_since(e, before).empty());
        }
        SUBCASE("paused bot refuses a manual BUY, a share-count BUY is refused") {
            REQUIRE(engine::set_bot_paused(*e.ctx, bot.id, true));
            CHECK(has(what_of([&] {
                          (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, *e.ledger->get_bot(bot.id), core::Action::Buy, std::nullopt,
                                                                std::nullopt, money("5000"), "p-key-3");
                      }),
                      "機器人已暫停或停止加碼"));
            REQUIRE(engine::set_bot_paused(*e.ctx, bot.id, false));
            CHECK(has(what_of([&] {
                          (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, *e.ledger->get_bot(bot.id), core::Action::Buy, 5, std::nullopt,
                                                                std::nullopt, "p-key-4");
                      }),
                      "不支援指定總股數"));
        }
    }

    TEST_CASE("P1-23 TW: constituents bought today are T+0 locked, a manual exit sends nothing") {
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 10), false);
        const std::string id = make_etf(e, "2330", "100", "2317", "200");
        const auto bot0 = make_bot(e, id);
        (void)engine::evaluate_bot(*e.ctx, *e.gw, bot0.id);
        REQUIRE(e.mock->place_calls == 2);
        fill_all_open(e);
        const auto bot = *e.ledger->get_bot(bot0.id);
        REQUIRE(bot.total_shares.is_positive());
        const std::size_t before = e.mock->placed.size();
        CHECK(has(what_of([&] {
                      (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, std::nullopt, std::nullopt, std::nullopt,
                                                            "tw-key-1");
                  }),
                  "目前沒有可賣股數"));
        CHECK(e.mock->placed.size() == before);
    }

    TEST_CASE("P1-23 close_bot: an ETF bot is paused and every constituent sold; off-hours refused before anything changes") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        const auto bot = holding_etf_bot(e);
        engine::CloseBotRequest lim;
        lim.mode = engine::CloseMode::LimitSell;
        lim.limit_price = px("100");
        CHECK(has(what_of([&] { (void)engine::close_bot(*e.ctx, *e.gw, bot.id, lim); }), "不支援單一限價"));
        engine::CloseBotRequest req;
        req.mode = engine::CloseMode::ProtectiveSell;
        SUBCASE("regular hours") {
            const std::size_t before = e.mock->placed.size();
            const auto r = engine::close_bot(*e.ctx, *e.gw, bot.id, req);
            CHECK(r.etf_basket.value("etf_basket", false));
            const auto sent = placed_since(e, before);
            REQUIRE(sent.size() == 2);
            for (const auto& s : sent) {
                CHECK(s.action == core::Action::Sell);
                CHECK(s.quantity == held(bot, s.symbol.value()));
            }
            CHECK(engine::bot_paused(*e.ledger->get_bot(bot.id)));
            CHECK(r.to_json().contains("etf_basket"));
        }
        SUBCASE("off hours") {
            e.clock.set_utc_ms(ny("2026-12-07", 20));
            CHECK(has(what_of([&] { (void)engine::close_bot(*e.ctx, *e.gw, bot.id, req); }), "自組 ETF 機器人請於開盤後執行"));
            CHECK_FALSE(engine::bot_paused(*e.ledger->get_bot(bot.id)));  // nothing half-applied
        }
    }

    TEST_CASE("P1-23 delete: refusal texts, open-order block, transfer of every constituent with its cost basis") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        const auto bot = holding_etf_bot(e);
        const auto nv = row(bot, "NVDA"), av = row(bot, "AVGO");
        const std::string no_transfer = what_of([&] { (void)engine::delete_bot(*e.ctx, bot.id, false); });
        CHECK(has(no_transfer, "自組 ETF 機器人仍持有成分股（NVDA " + std::to_string(nv.shares.count()) + " 股、AVGO " +
                                   std::to_string(av.shares.count()) + " 股）"));
        CHECK(has(no_transfer, "禁止直接刪除以免庫存孤兒化"));
        // the standalone pool transfer points to the delete (Python has no partial ETF transfer)
        CHECK(has(what_of([&] { (void)engine::transfer_bot_shares_to_manual(*e.ctx, bot.id); }), "刪除機器人並將持股轉入手動現股"));
        // an existing manual NVDA position is merged, its realized PnL kept
        storage::ManualPosition mp;
        mp.symbol = "NVDA";
        mp.shares = Shares::of(10);
        mp.avg_cost = px("90");
        mp.total_cost_basis = money("900");
        mp.realized_pnl_usd = money("5");
        e.ledger->save_manual_position(mp, e.ctx->now_iso());
        SUBCASE("a working sell whose cancel is not confirmed blocks the delete") {
            (void)etf::place_manual_etf_bot_order(*e.ctx, *e.gw, bot, core::Action::Sell, std::nullopt, ratio("50"), std::nullopt, "d-key-1");
            REQUIRE_FALSE(e.ledger->list_open_orders().empty());
            CHECK(has(what_of([&] { (void)engine::delete_bot(*e.ctx, bot.id, true); }), "未確認撤銷／待核對委託"));
            CHECK(e.ledger->get_bot(bot.id).has_value());
            CHECK(e.ledger->get_manual_position("NVDA")->shares == Shares::of(10));
        }
        SUBCASE("transfer") {
            REQUIRE(engine::delete_bot(*e.ctx, bot.id, true));
            CHECK_FALSE(e.ledger->get_bot(bot.id).has_value());
            const auto mn = e.ledger->get_manual_position("NVDA").value();
            CHECK(mn.shares == Shares::of(10) + nv.shares);
            CHECK(mn.total_cost_basis == money("900") + nv.total_cost_basis);
            CHECK(mn.avg_cost ==
                  engine::per_share_2dp(core::notional(px("90"), Shares::of(10)) + core::notional(nv.avg_cost, nv.shares), mn.shares.count()));
            CHECK(mn.realized_pnl_usd == money("5"));
            const auto ma = e.ledger->get_manual_position("AVGO").value();
            CHECK(ma.shares == av.shares);
            CHECK(ma.total_cost_basis == av.total_cost_basis);
            CHECK(ma.avg_cost == engine::per_share_2dp(core::notional(av.avg_cost, av.shares), av.shares.count()));
            CHECK(e.saw("bot_deleted"));
        }
        SUBCASE("a failure on the second constituent rolls the whole delete back") {
            auto broken = bot;
            REQUIRE(broken.etf_constituents.size() == 2);
            REQUIRE(broken.etf_constituents.front().symbol == "NVDA");
            auto& c = broken.etf_constituents.back();
            REQUIRE(c.symbol == "AVGO");
            REQUIRE(c.shares.count() > 4);
            // Force the legacy average-times-shares path after the first transfer.
            c.pure_cost.reset();
            c.total_cost_basis = Money{};
            c.avg_cost = Px::from_raw(std::numeric_limits<std::int64_t>::max() / 4);
            e.ledger->save_bot(broken, e.ctx->now_iso());
            // the transfer itself refuses to run outside a transaction
            CHECK_THROWS_AS(etf::transfer_etf_bot_shares_to_manual(*e.ctx, broken), std::logic_error);
            // inside delete_bot: NVDA is written first, then AVGO's cost overflows (the transfer's own notional)
            CHECK(has(what_of([&] { (void)engine::delete_bot(*e.ctx, bot.id, true); }), "fixed-point mul"));
            CHECK(e.ledger->get_bot(bot.id).has_value());  // not deleted
            const auto restored = e.ledger->get_manual_position("NVDA");
            REQUIRE(restored.has_value());
            CHECK(restored->shares == mp.shares);
            CHECK(restored->total_cost_basis == mp.total_cost_basis);
            CHECK(restored->pure_cost == mp.pure_cost);
            CHECK(restored->realized_pnl_usd == mp.realized_pnl_usd);
            CHECK_FALSE(e.ledger->get_kv("manual_transfer_ckpt:NVDA").has_value());
            CHECK_FALSE(e.ledger->get_manual_position("AVGO").has_value());
        }
    }
}

TEST_SUITE("m4.fix2.etf.http") {
    TEST_CASE("P1-23 HTTP: manual-order BUY budget / SELL ratio / SELL all / replay, delete with transfer (paper)") {
        using namespace m4capi;
        Rig rig;
        auto th = rig.call("GET", "/api/custom-etfs/themes");
        REQUIRE(th.status == 200);
        REQUIRE(!th.json.empty());
        const auto theme = th.json[0];
        Json cons = Json::array();
        for (const auto& c : theme["constituents"]) {
            cons.push_back(Json{{"symbol", c["symbol"]}, {"name_zh", c["name_zh"]}, {"target_weight_pct", c["target_weight_pct"]}});
        }
        auto c = rig.post("/api/custom-etfs", Json{{"ticker", "EXITETF"}, {"name", "Exit ETF"}, {"constituents", cons}}, "paper",
                          idem("fix2etf-etf-0001"));
        REQUIRE(c.status == 200);
        const std::string etf_id = c.json["id"].get<std::string>();
        auto b = rig.post("/api/bots", Json{{"custom_etf_id", etf_id}, {"budget_usd", 400000}}, "paper", idem("fix2etf-bot-0001"));
        REQUIRE_MESSAGE(b.status == 200, b.raw.body);
        const std::string bot_id = b.json["id"].get<std::string>();
        const std::string mo = "/api/bots/" + bot_id + "/manual-order";
        // nothing held yet: the ETF path answers (pre-fix: "自組 ETF 機器人請改用 ETF 籃子委託")
        auto none = rig.post(mo, Json{{"action", "SELL"}}, "paper", idem("fix2etf-man-0000"));
        CHECK(none.status == 400);
        CHECK(none.detail() == "目前持倉為 0，無法賣出");
        auto buy = rig.post(mo, Json{{"action", "BUY"}, {"budget_usd", 50000}}, "paper", idem("fix2etf-man-0001"));
        REQUIRE_MESSAGE(buy.status == 200, buy.raw.body);
        CHECK(buy.json["etf_basket"] == true);
        CHECK(buy.json["title"] == "手動加碼");
        auto ratio_sell = rig.post(mo, Json{{"action", "SELL"}, {"sell_ratio_pct", 50}}, "paper", idem("fix2etf-man-0002"));
        REQUIRE_MESSAGE(ratio_sell.status == 200, ratio_sell.raw.body);
        CHECK(ratio_sell.json["title"] == "手動賣出 50%");
        auto all = rig.post(mo, Json{{"action", "SELL"}}, "paper", idem("fix2etf-man-0003"));
        REQUIRE_MESSAGE(all.status == 200, all.raw.body);
        CHECK(all.json["title"] == "手動全部賣出");
        CHECK(all.json["action"] == "SELL");
        auto replay = rig.post(mo, Json{{"action", "SELL"}}, "paper", idem("fix2etf-man-0003"));
        CHECK(replay.status == 200);
        CHECK(replay.json.value("idempotent_replay", false));
        // a 100 % exit left the bot sell-only (Python _halt_bot_buys): a BUY is refused until buying is resumed
        auto blocked = rig.post(mo, Json{{"action", "BUY"}, {"budget_usd", 50000}}, "paper", idem("fix2etf-man-000x"));
        CHECK(blocked.status == 400);
        CHECK(blocked.detail() == "機器人已暫停或停止加碼，請先恢復後再手動買進");
        auto resume = rig.call("PATCH", "/api/bots/" + bot_id, Json{{"buy_paused", false}}.dump());
        REQUIRE_MESSAGE(resume.status == 200, resume.raw.body);
        // buy again, then leave through delete-with-transfer
        auto buy2 = rig.post(mo, Json{{"action", "BUY"}, {"budget_usd", 50000}}, "paper", idem("fix2etf-man-0004"));
        REQUIRE_MESSAGE(buy2.status == 200, buy2.raw.body);
        auto refused = rig.call("DELETE", "/api/bots/" + bot_id);
        CHECK(refused.status == 400);
        CHECK(has(refused.detail(), "自組 ETF 機器人仍持有成分股"));
        auto del = rig.call("DELETE", "/api/bots/" + bot_id + "?transfer_shares_to_manual=true");
        REQUIRE_MESSAGE(del.status == 200, del.raw.body);
        CHECK(del.json == Json{{"deleted", true}});
        auto dash = rig.call("GET", "/api/dashboard");
        REQUIRE(dash.status == 200);
        const std::string dump = dash.json.dump();
        CHECK(has(dump, cons[0]["symbol"].get<std::string>()));
    }
}
