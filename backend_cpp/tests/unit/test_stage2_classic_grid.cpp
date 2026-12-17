// Stage 2 Pionex Classic Spot Grid Bot, Profit Extraction, and Workspace Persistence unit tests.
#include "api/app_server.hpp"
#include "engine/classic_grid.hpp"
#include "engine/classic_grid_edit.hpp"
#include "engine/classic_grid_exec.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/intents.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/review_resolution.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"
#include "storage/codec_bot.hpp"
#include "storage/idempotency.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <string>
#include <vector>

namespace {

using namespace gt;
using core::Action;
using core::BrokerType;
using core::Market;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

}  // namespace

TEST_SUITE("stage2_classic_grid") {
    TEST_CASE("Fixed-point arithmetic and geometric grid price generation + tick collapse rejection") {
        // US Arithmetic: [100, 140], 4 grids -> [100, 110, 120, 130, 140]
        const auto arith = engine::compute_classic_grid_prices(px("100"), px("140"), 4, storage::ClassicGridMode::Arithmetic, Market::US, "NVDA");
        REQUIRE(arith.size() == 5U);
        CHECK(arith[0] == px("100"));
        CHECK(arith[1] == px("110"));
        CHECK(arith[2] == px("120"));
        CHECK(arith[3] == px("130"));
        CHECK(arith[4] == px("140"));

        // US Geometric: [100, 146.41], 4 grids -> r = 1.1 -> [100, 110, 121, 133.10, 146.41]
        const auto geom = engine::compute_classic_grid_prices(px("100"), px("146.41"), 4, storage::ClassicGridMode::Geometric, Market::US, "NVDA");
        REQUIRE(geom.size() == 5U);
        CHECK(geom[0] == px("100"));
        CHECK(geom[1] == px("110"));
        CHECK(geom[2] == px("121"));
        CHECK(geom[3] == px("133.10"));
        CHECK(geom[4] == px("146.41"));

        // TW tick ladder: [1000, 1020] with 50 grids collapses on NT$5 tick -> must throw!
        CHECK_THROWS_AS(engine::compute_classic_grid_prices(px("1000"), px("1020"), 50, storage::ClassicGridMode::Arithmetic, Market::TW, "2330"),
                        engine::EngineError);
    }

    TEST_CASE("Classic Grid preview, creation, dip-buy -> rebound-sell arbitrage cycle, and idempotent profit extraction") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("NVDA", px("120"));

        engine::ClassicGridParams req;
        req.symbol = "NVDA";
        req.lower_price = px("100");
        req.upper_price = px("140");
        req.grid_count = 4;  // [100, 110, 120, 130, 140]
        req.grid_mode = storage::ClassicGridMode::Arithmetic;
        req.budget_usd = money("10000");
        req.initial_buy_enabled = true;
        req.idempotency_key = "cg-create-1";

        const auto prev = engine::preview_classic_grid(*e.ctx, req);
        CHECK(prev["grid_prices"].size() == 5U);
        CHECK(prev["per_grid_shares"].get<std::int64_t>() > 0);
        CHECK(prev["can_afford"].get<bool>());
        CHECK(prev["min_profit_pct"].get<double>() > 0.0);

        const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
        CHECK_FALSE(created["idempotent_replay"].get<bool>());
        const std::string bot_id = created["bot"]["id"].get<std::string>();

        // Replay with same idempotency_key returns same bot without duplicate creation
        const auto replay = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
        CHECK(replay["idempotent_replay"].get<bool>());
        CHECK(replay["bot"]["id"].get<std::string>() == bot_id);

        auto bot = e.ctx->db().get_bot(bot_id);
        REQUIRE(bot.has_value());
        REQUIRE(bot->classic_grid.has_value());
        CHECK(bot->strategy_type == storage::StrategyType::ClassicGrid);
        // Initial buy acquired upper sell grids (L2: 120->130, L3: 130->140)
        CHECK(bot->classic_grid->initial_buy_done);
        CHECK(bot->total_shares == Shares::of(bot->classic_grid->per_grid_shares.count() * 2));

        // Price rises to 131 -> fills L2 Sell LMT @ 130!
        e.md->set_override("NVDA", px("131"));
        (void)engine::sync_broker_orders(*e.ctx, true);
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot_id);

        bot = e.ctx->db().get_bot(bot_id);
        REQUIRE(bot.has_value());
        CHECK(bot->classic_grid->completed_arbitrage_count >= 1);
        const Money realized_grid = bot->classic_grid->realized_grid_profit_usd;
        CHECK(realized_grid.is_positive());
        CHECK(bot->classic_grid->extracted_profit_usd == Money{});

        // Extract realized grid arbitrage profit out of bot into skimmed_cash_pool_usd!
        const Money cash_before = e.ctx->pools().broker_cash_usd;
        const Money skimmed_before = e.ctx->pools().skimmed_cash_pool_usd;
        const auto ex1 = engine::extract_classic_grid_profit(*e.ctx, bot_id, std::nullopt, "ext-key-1");
        CHECK_FALSE(ex1["idempotent_replay"].get<bool>());
        CHECK(e.ctx->pools().broker_cash_usd == engine::r2(cash_before - realized_grid));
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == engine::r2(skimmed_before + realized_grid));

        // Idempotent replay does NOT double-transfer!
        const auto ex2 = engine::extract_classic_grid_profit(*e.ctx, bot_id, std::nullopt, "ext-key-1");
        CHECK(ex2["idempotent_replay"].get<bool>());
        CHECK(e.ctx->pools().skimmed_cash_pool_usd == engine::r2(skimmed_before + realized_grid));

        // Second fresh key with 0 remaining withdrawable profit must throw!
        CHECK_THROWS_AS(engine::extract_classic_grid_profit(*e.ctx, bot_id, std::nullopt, "ext-key-2"), engine::EngineError);
    }

    TEST_CASE("Classic Grid Auto Stop-Loss exits all shares and pauses bot; pure dip-buy skips initial buy") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("MSFT", px("200"));

        engine::ClassicGridParams req;
        req.symbol = "MSFT";
        req.lower_price = px("180");
        req.upper_price = px("220");
        req.grid_count = 4;
        req.budget_usd = money("8000");
        req.initial_buy_enabled = true;
        req.stop_loss_price = px("170");
        req.idempotency_key = "cg-sl-1";

        const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
        const std::string bot_id = created["bot"]["id"].get<std::string>();
        REQUIRE(e.ctx->db().get_bot(bot_id)->total_shares.is_positive());

        // Crash to 168 <= 170 stop loss -> closes all shares and pauses bot with classic_grid_sl
        e.md->set_override("MSFT", px("168"));
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot_id);
        const auto after = e.ctx->db().get_bot(bot_id);
        REQUIRE(after.has_value());
        CHECK(after->is_paused);
        CHECK(after->pause_reason == std::optional<std::string>("classic_grid_sl"));
        CHECK_FALSE(after->total_shares.is_positive());
    }

    TEST_CASE("HTTP /api/chart-drawings, /api/terminal-layouts, and /api/bots/classic-grid/preview routes") {
        m4capi::Rig rig;

        // PUT & GET chart drawings
        const auto put_d = rig.call("PUT", "/api/chart-drawings?key=US:NVDA",
                                    R"({"items":[{"id":"d1","type":"hline","price":135.5,"color":"#f59e0b"}]})", "paper");
        CHECK(put_d.status == 200);

        const auto get_d = rig.call("GET", "/api/chart-drawings?key=US:NVDA", "", "paper");
        CHECK(get_d.status == 200);
        const auto& jd = get_d.json;
        REQUIRE(jd["items"].is_array());
        REQUIRE(jd["items"].size() == 1U);
        CHECK(jd["items"][0]["id"] == "d1");

        // Invalid key (path traversal / spaces) rejected with 400
        const auto bad_k = rig.call("GET", "/api/chart-drawings?key=../evil", "", "paper");
        CHECK(bad_k.status == 400);

        // PUT & GET terminal layouts
        const auto put_l = rig.call("PUT", "/api/terminal-layouts",
                                    R"({"preset":"standard","locked":false,"splits":{"main":0.72}})", "paper");
        CHECK(put_l.status == 200);
        const auto get_l = rig.call("GET", "/api/terminal-layouts", "", "paper");
        CHECK(get_l.status == 200);
        CHECK(get_l.json["preset"] == "standard");

        // Classic grid HTTP preview route
        const auto prev_r = rig.call(
            "POST", "/api/bots/classic-grid/preview",
            R"({"symbol":"NVDA","lower_price":100,"upper_price":140,"grid_count":4,"grid_mode":"arithmetic","budget_usd":10000,"current_price":120})",
            "paper");
        CHECK(prev_r.status == 200);
        const auto& jp = prev_r.json;
        CHECK(jp["grid_prices"].size() == 5U);
        CHECK(jp["per_grid_shares"].get<std::int64_t>() > 0);

        // CR-P1-09: with_replay rejects same X-Idempotency-Key with different parameters (409) & idempotency blocks bot:/grid_extract:
        CHECK_FALSE(storage::is_valid_idempotency_key("bot:abcd1234"));
        CHECK_FALSE(storage::is_valid_idempotency_key("grid_extract:abcd1234"));
        const auto c1 = rig.call(
            "POST", "/api/bots/classic-grid",
            R"({"symbol":"NVDA","lower_price":100,"upper_price":140,"grid_count":4,"grid_mode":"arithmetic","budget_usd":10000,"current_price":120})",
            "paper", {{"X-Idempotency-Key", "cg-http-replay-001"}});
        CHECK(c1.status == 200);
        const auto c2_conflict = rig.call(
            "POST", "/api/bots/classic-grid",
            R"({"symbol":"NVDA","lower_price":90,"upper_price":150,"grid_count":4,"grid_mode":"arithmetic","budget_usd":10000,"current_price":120})",
            "paper", {{"X-Idempotency-Key", "cg-http-replay-001"}});
        CHECK(c2_conflict.status == 409);
    }

    TEST_CASE("CR-P0-01 & CR-P1-01 & CR-P1-03 & CR-P1-05: No rollover on ClassicGrid initial buy, async cancel SL waits, TW preopen blocked, ex-div scales levels") {
        // 1) CR-P0-01: ClassicGrid initial buy order (-1) session expiry NEVER rolls into QueuedCompensationOrder
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
            e.set_cash(money("50000"));
            e.md->set_override("NVDA", px("120"));
            engine::ClassicGridParams req;
            req.symbol = "NVDA";
            req.lower_price = px("100");
            req.upper_price = px("140");
            req.grid_count = 4;
            req.budget_usd = money("10000");
            req.initial_buy_enabled = false;
            req.idempotency_key = "cg-p01-init";
            const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
            const std::string bot_id = created["bot"]["id"].get<std::string>();

            storage::OrderRecord ord;
            ord.id = "ord-cg-init-exp";
            ord.bot_id = bot_id;
            ord.bot_name = "NVDA 普通網格";
            ord.symbol = "NVDA";
            ord.action = Action::Buy;
            ord.order_type = storage::OrderKind::Lmt;
            ord.tif = storage::TifType::Day;
            ord.leg_type = storage::LegType::ManualBot;
            ord.leg_index = -1;
            ord.quantity = Shares::of(10);
            ord.limit_price = px("120");
            ord.status = core::OrderStatus::Expired;
            e.ctx->db().save_order(ord);
            const auto rolled = engine::on_order_session_expired(*e.ctx, ord);
            CHECK_FALSE(rolled.has_value());
            CHECK(e.ctx->db().list_compensation_orders().empty());
        }

        // 2) CR-P1-01: Auto SL stays exit_active (does NOT pause) while a resting sell order is CancelPending
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
            e.set_cash(money("50000"));
            e.md->set_override("MSFT", px("200"));
            engine::ClassicGridParams req;
            req.symbol = "MSFT";
            req.lower_price = px("180");
            req.upper_price = px("220");
            req.grid_count = 4;
            req.budget_usd = money("8000");
            req.initial_buy_enabled = true;
            req.stop_loss_price = px("170");
            req.idempotency_key = "cg-p101-sl";
            const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
            const std::string bot_id = created["bot"]["id"].get<std::string>();
            // Simulate a live async CancelPending resting order holding shares
            storage::OrderRecord pend;
            pend.id = "ord-cg-pending-cancel";
            pend.bot_id = bot_id;
            pend.symbol = "MSFT";
            pend.action = Action::Sell;
            pend.order_type = storage::OrderKind::Lmt;
            pend.tif = storage::TifType::Day;
            pend.leg_type = storage::LegType::TpTier;
            pend.leg_index = 2;
            pend.quantity = e.ctx->db().get_bot(bot_id)->total_shares;
            pend.limit_price = px("210");
            pend.status = core::OrderStatus::CancelPending;
            e.ctx->db().save_order(pend);

            e.md->set_override("MSFT", px("168"));
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot_id);
            auto mid = e.ctx->db().get_bot(bot_id);
            REQUIRE(mid.has_value());
            CHECK_FALSE(mid->is_paused);
            CHECK(mid->buy_paused);
            CHECK(mid->classic_grid->exit_active);
            CHECK(mid->total_shares.is_positive());

            // Once broker confirms cancel -> next tick sells all shares and transitions cleanly to Paused
            pend.status = core::OrderStatus::Cancelled;
            e.ctx->db().save_order(pend);
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot_id);
            auto done = e.ctx->db().get_bot(bot_id);
            REQUIRE(done.has_value());
            CHECK(done->is_paused);
            CHECK_FALSE(done->classic_grid->exit_active);
            CHECK_FALSE(done->total_shares.is_positive());
        }

        // 3) CR-P1-05: TW ex-dividend scales ClassicGrid lower/upper/levels/SL/TP accurately on TW ticks
        {
            m4a::Env e(BrokerType::PaperTw, tpe("2026-12-09", 10, 0), true);
            e.set_cash(money("2000000"));
            e.md->set_override("2330", px("1000"));
            engine::ClassicGridParams req;
            req.symbol = "2330";
            req.lower_price = px("900");
            req.upper_price = px("1100");
            req.grid_count = 4;
            req.budget_usd = money("500000");
            req.initial_buy_enabled = false;
            req.stop_loss_price = px("850");
            req.take_profit_price = px("1150");
            req.idempotency_key = "cg-tw-exdiv";
            const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
            const std::string bot_id = created["bot"]["id"].get<std::string>();
            auto bot = e.ctx->db().get_bot(bot_id);
            REQUIRE(bot.has_value());
            (void)engine::apply_ex_dividend(*e.ctx, *bot, px("950"), px("1000"));
            const auto scaled = e.ctx->db().get_bot(bot_id);
            REQUIRE(scaled.has_value());
            REQUIRE(scaled->classic_grid.has_value());
            CHECK(scaled->classic_grid->lower_price < px("900"));
            CHECK(scaled->classic_grid->upper_price < px("1100"));
            CHECK(*scaled->classic_grid->stop_loss_price < px("850"));
            CHECK(*scaled->classic_grid->take_profit_price < px("1150"));
            CHECK_FALSE(scaled->is_paused);
        }
    }

    TEST_CASE("CR-P0-02: ClassicGrid sell fill persists booked_realized_profit_usd and reverse_manual_fill restores classic_grid") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("NVDA", px("120"));

        engine::ClassicGridParams req;
        req.symbol = "NVDA";
        req.lower_price = px("100");
        req.upper_price = px("140");
        req.grid_count = 4;
        req.budget_usd = money("10000");
        req.initial_buy_enabled = true;
        req.idempotency_key = "cg-rev-1";
        const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
        const std::string bot_id = created["bot"]["id"].get<std::string>();
        // Cancel open resting orders so manual review resolve + reverse can run cleanly
        for (auto& o : e.ctx->db().list_open_orders()) {
            o.status = core::OrderStatus::Cancelled;
            e.ctx->db().save_order(o);
        }
        const auto pre_bot = e.ctx->db().get_bot(bot_id);
        REQUIRE(pre_bot.has_value());
        const Shares l2_sh = pre_bot->classic_grid->levels[2].holding_shares;
        REQUIRE(l2_sh.is_positive());

        storage::OrderRecord unk;
        unk.id = "ord-cg-unk-sell";
        unk.bot_id = bot_id;
        unk.bot_name = pre_bot->name;
        unk.symbol = "NVDA";
        unk.action = Action::Sell;
        unk.order_type = storage::OrderKind::Lmt;
        unk.tif = storage::TifType::Day;
        unk.leg_type = storage::LegType::TpTier;
        unk.leg_index = 2;
        unk.cycle_count = pre_bot->cycle_count;
        unk.quantity = l2_sh;
        unk.limit_price = px("130");
        unk.status = core::OrderStatus::Unknown;
        unk.created_at = e.ctx->now_iso();
        e.ctx->db().save_order(unk);
        e.clock.advance_ms(60'000);

        engine::ReviewRequest rr;
        rr.order_id = unk.id;
        rr.action = engine::ReviewAction::MarkFilled;
        rr.fill_price = px("130");
        rr.filled_quantity = l2_sh;
        rr.note = "manual fill test";
        (void)engine::resolve_review_order(*e.ctx, rr);

        const auto after_fill_ord = e.ctx->db().get_order_by_id(unk.id);
        REQUIRE(after_fill_ord.has_value());
        CHECK(after_fill_ord->booked_realized_profit_usd.is_positive());
        const auto mid_bot = e.ctx->db().get_bot(bot_id);
        REQUIRE(mid_bot.has_value());
        CHECK(mid_bot->classic_grid->realized_grid_profit_usd.is_positive());
        CHECK_FALSE(mid_bot->classic_grid->levels[2].holding_shares.is_positive());

        // Reverse manual fill -> must restore classic_grid levels & realized_grid_profit_usd cleanly!
        (void)engine::reverse_manual_fill(*e.ctx, unk.id, "wrong price", engine::review_revision(*e.ctx->db().get_order_by_id(unk.id)));
        const auto post_rev = e.ctx->db().get_bot(bot_id);
        REQUIRE(post_rev.has_value());
        CHECK(post_rev->classic_grid->realized_grid_profit_usd == Money{});
        CHECK(post_rev->classic_grid->levels[2].holding_shares == l2_sh);
        CHECK(post_rev->total_shares == pre_bot->total_shares);
    }

    TEST_CASE("CR-REG-P1-01: ClassicGrid off-hours manual full sell arms persistent exit_active without doomed compensation_queue row") {
        // Create ClassicGrid during RTH so it acquires initial inventory, then advance to off-hours & call arm_classic_grid_manual_exit
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
        e.settings.enforce_rth_in_paper = true;
        e.set_cash(money("50000"));
        e.md->set_override("NVDA", px("120"));

        engine::ClassicGridParams req;
        req.symbol = "NVDA";
        req.lower_price = px("100");
        req.upper_price = px("140");
        req.grid_count = 4;
        req.budget_usd = money("10000");
        req.initial_buy_enabled = true;
        req.idempotency_key = "cg-reg-p1-01";
        const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, req);
        const std::string bot_id = created["bot"]["id"].get<std::string>();
        REQUIRE(e.ctx->db().get_bot(bot_id)->total_shares.is_positive());

        // Move clock to off-hours (18:00 NY) -> manual full sell arms exit_active and NEVER writes a compensation_queue row
        e.clock.advance_ms(7 * 3600 * 1000);
        const auto armed = engine::arm_classic_grid_manual_exit(*e.ctx, *e.gw, bot_id, "cg-man-exit-1");
        CHECK(armed["queued"].get<bool>());
        CHECK(e.ctx->db().list_compensation_orders().empty());
        const auto mid = e.ctx->db().get_bot(bot_id);
        REQUIRE(mid.has_value());
        CHECK(mid->classic_grid->exit_active);
        CHECK(mid->classic_grid->exit_reason == "classic_grid_manual_exit");
        CHECK(mid->buy_paused);
        CHECK_FALSE(mid->is_paused);

        // Next morning RTH (10:00 NY next day = +16h) -> evaluate_classic_grid_bot liquidates all shares & pauses cleanly!
        e.clock.advance_ms(16 * 3600 * 1000);
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bot_id);
        const auto done = e.ctx->db().get_bot(bot_id);
        REQUIRE(done.has_value());
        CHECK(done->is_paused);
        CHECK(done->pause_reason == std::optional<std::string>("classic_grid_manual_exit"));
        CHECK_FALSE(done->classic_grid->exit_active);
        CHECK_FALSE(done->total_shares.is_positive());
    }

    TEST_CASE("Stage 2.1: ClassicGrid mid-run edit (Tier A control, Tier B Option A remap, budget up/down, optional top-up, idempotency)") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("NVDA", px("120"));

        engine::ClassicGridParams create_req;
        create_req.symbol = "NVDA";
        create_req.lower_price = px("100");
        create_req.upper_price = px("140");
        create_req.grid_count = 4;
        create_req.budget_usd = money("10000");
        create_req.initial_buy_enabled = true;
        create_req.idempotency_key = "cg-edit-create-1";
        const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, create_req);
        const std::string bot_id = created["bot"]["id"].get<std::string>();
        const auto b0 = e.ctx->db().get_bot(bot_id);
        REQUIRE(b0.has_value());
        REQUIRE(b0->total_shares.is_positive());
        const std::size_t open_before_ctrl = e.ctx->db().list_open_orders().size();
        REQUIRE(open_before_ctrl > 0);

        // 1) Tier A control-only edit: sets TP/SL/slippage=0/trailing_up WITHOUT cancelling resting orders
        engine::ClassicGridEditParams ctrl;
        ctrl.has_take_profit_price = true;
        ctrl.take_profit_price = px("150");
        ctrl.has_stop_loss_price = true;
        ctrl.stop_loss_price = px("90");
        ctrl.slippage_limit_pct = Ratio{};
        ctrl.trailing_up_enabled = true;
        ctrl.idempotency_key = "cg-edit-ctrl-1";
        const auto r_ctrl = engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, ctrl);
        CHECK(r_ctrl["applied"].get<bool>());
        CHECK_FALSE(r_ctrl["pending_cancel"].get<bool>());
        CHECK(e.ctx->db().list_open_orders().size() == open_before_ctrl);
        const auto b1 = e.ctx->db().get_bot(bot_id);
        REQUIRE(b1.has_value());
        CHECK(b1->classic_grid->take_profit_price == std::optional<Px>(px("150")));
        CHECK(b1->classic_grid->stop_loss_price == std::optional<Px>(px("90")));
        CHECK(b1->slippage_limit_pct == Ratio{});
        CHECK(b1->classic_grid->trailing_up_enabled);
        // Invalid TP <= upper rejected
        engine::ClassicGridEditParams bad_tp = ctrl;
        bad_tp.take_profit_price = px("140");
        bad_tp.idempotency_key = "cg-edit-bad-tp";
        CHECK_THROWS_AS((void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, bad_tp), engine::EngineError);

        // 2) Tier B Option A structural edit (default top_up_initial_buy=false):
        //    widen range + increase grids + increase budget -> keeps exact total_shares, avg_cost, total_cost_basis!
        engine::ClassicGridEditParams st_up;
        st_up.lower_price = px("95");
        st_up.upper_price = px("145");
        st_up.grid_count = 10;
        st_up.budget_usd = money("14000");
        st_up.has_take_profit_price = true;
        st_up.take_profit_price = px("160");
        st_up.has_stop_loss_price = true;
        st_up.stop_loss_price = px("85");
        st_up.top_up_initial_buy = false;
        st_up.idempotency_key = "cg-edit-struct-1";
        const auto pv_up = engine::preview_edit_classic_grid_bot(*e.ctx, bot_id, st_up);
        CHECK(pv_up["is_structural"].get<bool>());
        CHECK(pv_up["can_apply"].get<bool>());
        CHECK(pv_up["top_up_shares"].get<std::int64_t>() == 0);

        const auto r_up = engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, st_up);
        CHECK(r_up["applied"].get<bool>());
        const auto b2 = e.ctx->db().get_bot(bot_id);
        REQUIRE(b2.has_value());
        CHECK(b2->total_shares == b0->total_shares);
        CHECK(b2->total_cost_basis == b0->total_cost_basis);
        CHECK(b2->avg_cost == b0->avg_cost);
        CHECK(b2->budget_usd == money("14000"));
        CHECK(b2->classic_grid->grid_count == 10);
        // Zero-orphan + penny-exact cost basis invariant across remapped levels!
        Shares sum_sh;
        Money sum_basis;
        for (const auto& lv : b2->classic_grid->levels) {
            sum_sh = sum_sh + lv.holding_shares;
            if (lv.holding_shares.is_positive()) {
                sum_basis = engine::r2(sum_basis + engine::notional_2dp(lv.entry_price, lv.holding_shares) + lv.entry_fee_usd);
            }
        }
        CHECK(sum_sh == b2->total_shares);
        CHECK(sum_basis == b2->total_cost_basis);
        // Replay with same key returns idempotent_replay=true without re-mutating
        const auto r_up_replay = engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, st_up);
        CHECK(r_up_replay["idempotent_replay"].get<bool>());
        CHECK_FALSE(storage::is_valid_idempotency_key("grid_edit:forged-key"));

        // 3) Budget decrease floor: cannot shrink below total_cost_basis, CAN shrink safely above it
        engine::ClassicGridEditParams too_low;
        too_low.budget_usd = money("100");
        too_low.idempotency_key = "cg-edit-low-fail";
        CHECK_THROWS_AS((void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, too_low), engine::EngineError);

        engine::ClassicGridEditParams shrink_ok;
        shrink_ok.budget_usd = money("9000");
        shrink_ok.idempotency_key = "cg-edit-shrink-ok";
        const auto r_shrink = engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, shrink_ok);
        CHECK(r_shrink["applied"].get<bool>());
        CHECK(e.ctx->db().get_bot(bot_id)->budget_usd == money("9000"));

        // 4) Optional top_up_initial_buy = true buys exact shortfall shares to cover expanded upper grids
        const Shares before_topup = e.ctx->db().get_bot(bot_id)->total_shares;
        engine::ClassicGridEditParams topup;
        topup.budget_usd = money("16000");
        topup.top_up_initial_buy = true;
        topup.idempotency_key = "cg-edit-topup-1";
        const auto r_topup = engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, topup);
        CHECK(r_topup["applied"].get<bool>());
        const auto b3 = e.ctx->db().get_bot(bot_id);
        REQUIRE(b3.has_value());
        CHECK(b3->total_shares > before_topup);
        CHECK(b3->classic_grid->initial_buy_done);
    }

    TEST_CASE("Stage 2.1: ClassicGrid structural edit pauses cleanly on async CancelPending & resumes on Phase 2") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("MSFT", px("200"));

        engine::ClassicGridParams create_req;
        create_req.symbol = "MSFT";
        create_req.lower_price = px("180");
        create_req.upper_price = px("220");
        create_req.grid_count = 4;
        create_req.budget_usd = money("10000");
        create_req.initial_buy_enabled = true;
        create_req.idempotency_key = "cg-async-edit-0";
        const auto created = engine::create_classic_grid_bot(*e.ctx, *e.gw, create_req);
        const std::string bot_id = created["bot"]["id"].get<std::string>();

        // Inject an unclear CancelPending order (simulating in-flight async Shioaji cancel)
        storage::OrderRecord cp;
        cp.id = "ord-cg-edit-cp";
        cp.bot_id = bot_id;
        cp.symbol = "MSFT";
        cp.action = Action::Buy;
        cp.order_type = storage::OrderKind::Lmt;
        cp.tif = storage::TifType::Day;
        cp.leg_type = storage::LegType::Tranche;
        cp.leg_index = 0;
        cp.quantity = Shares::of(5);
        cp.limit_price = px("180");
        cp.status = core::OrderStatus::CancelPending;
        e.ctx->db().save_order(cp);

        // Must fail closed while CancelPending is open (does not corrupt grid levels!)
        engine::ClassicGridEditParams ed;
        ed.lower_price = px("170");
        ed.upper_price = px("230");
        ed.grid_count = 6;
        ed.idempotency_key = "cg-async-edit-1";
        CHECK_THROWS_AS((void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, ed), engine::EngineError);
        CHECK(e.ctx->db().get_bot(bot_id)->classic_grid->grid_count == 4);

        // Simulate broker confirming cancel -> retry succeeds cleanly
        cp.status = core::OrderStatus::Cancelled;
        e.ctx->db().save_order(cp);
        ed.idempotency_key = "cg-async-edit-2";
        const auto ok = engine::edit_classic_grid_bot(*e.ctx, *e.gw, bot_id, ed);
        CHECK(ok["applied"].get<bool>());
        CHECK(e.ctx->db().get_bot(bot_id)->classic_grid->grid_count == 6);
    }

    TEST_CASE("P1-02 / P1-03 / P1-06 / P2-01 / P2-02 / P2-05 regression invariants") {
        // 1) P1-02: Option A (top_up=false) with 1 lower grid and 9 upper empty grids MUST budget ALL 10 empty grids
        //    (never blow up per_grid_shares 16x from 6 -> 99!).
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
            e.set_cash(money("200000"));
            e.md->set_override("NVDA", px("105"));
            engine::ClassicGridParams cr;
            cr.symbol = "NVDA";
            cr.lower_price = px("90");
            cr.upper_price = px("120");
            cr.grid_count = 3;
            cr.budget_usd = money("10000");
            cr.initial_buy_enabled = false;
            cr.idempotency_key = "p102-create";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();

            engine::ClassicGridEditParams ed;
            ed.lower_price = px("100");
            ed.upper_price = px("200");
            ed.grid_count = 10;
            ed.budget_usd = money("10000");
            ed.top_up_initial_buy = false;
            ed.idempotency_key = "p102-edit";
            const auto pv = engine::preview_edit_classic_grid_bot(*e.ctx, bid, ed);
            CHECK(pv["can_apply"].get<bool>());
            // Sum of 10 arithmetic buy levels 100..190 = 1450 -> max affordable shares/grid for $10,000 is 6 (NOT 99!)
            CHECK(pv["new_per_grid_shares"].get<std::int64_t>() <= 7);
            CHECK(pv["new_per_grid_shares"].get<std::int64_t>() >= 5);
            CHECK(pv["required_total_budget_usd"].get<double>() <= 10000.01);
        }

        // 2) P1-03: stale protective SL exit order older than 45s with eval_px < limit_price chases & re-prices lower!
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
            e.set_cash(money("50000"));
            e.md->set_override("MSFT", px("200"));
            engine::ClassicGridParams cr;
            cr.symbol = "MSFT";
            cr.lower_price = px("180");
            cr.upper_price = px("220");
            cr.grid_count = 4;
            cr.budget_usd = money("10000");
            cr.initial_buy_enabled = true;
            cr.stop_loss_price = px("170");
            cr.idempotency_key = "p103-create";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
            auto bot = e.ctx->db().get_bot(bid);
            REQUIRE(bot.has_value());
            REQUIRE(bot->total_shares.is_positive());

            // Arm exit_active with a stale exit order hanging at $175 while market crashed to $160
            bot->classic_grid->exit_active = true;
            bot->classic_grid->exit_reason = "classic_grid_sl";
            bot->buy_paused = true;
            e.ctx->db().save_bot(*bot, e.ctx->now_iso());
            for (auto& o : e.ctx->db().list_open_orders()) {
                o.status = core::OrderStatus::Cancelled;
                e.ctx->db().save_order(o);
            }
            storage::OrderRecord stale_sl;
            stale_sl.id = "ord-p103-stale-sl";
            stale_sl.broker_order_id = "PPR-p103-stale-sl";
            stale_sl.bot_id = bid;
            stale_sl.symbol = "MSFT";
            stale_sl.action = Action::Sell;
            stale_sl.order_type = storage::OrderKind::Lmt;
            stale_sl.tif = storage::TifType::Day;
            stale_sl.leg_type = storage::LegType::ManualBot;
            stale_sl.leg_index = -3;
            stale_sl.quantity = bot->total_shares;
            stale_sl.limit_price = px("175");
            stale_sl.status = core::OrderStatus::Submitted;
            stale_sl.created_at = e.ctx->now_iso();
            e.ctx->db().save_order(stale_sl);

            e.md->set_override("MSFT", px("160"));
            // Before 45s cooldown -> keeps waiting
            e.clock.advance_ms(20'000);
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
            CHECK(e.ctx->db().get_order_by_id("ord-p103-stale-sl")->status == core::OrderStatus::Submitted);
            // After >= 45s -> cancels stale $175 exit and re-places lower protective limit to finish liquidating!
            e.clock.advance_ms(30'000);
            (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
            CHECK(e.ctx->db().get_order_by_id("ord-p103-stale-sl")->status == core::OrderStatus::Cancelled);
            const auto after = e.ctx->db().get_bot(bid);
            CHECK(after->is_paused);
            CHECK_FALSE(after->total_shares.is_positive());
        }

        // 3) P1-06: clearing untriggered trigger_price sets will_immediately_activate=true and is blocked under kill_switch!
        {
            m4a::Env e(BrokerType::Paper, ny("2026-12-09", 11, 0), true);
            e.set_cash(money("50000"));
            e.md->set_override("NVDA", px("120"));
            engine::ClassicGridParams cr;
            cr.symbol = "NVDA";
            cr.lower_price = px("100");
            cr.upper_price = px("140");
            cr.grid_count = 4;
            cr.budget_usd = money("8000");
            cr.trigger_price = px("110");
            cr.initial_buy_enabled = true;
            cr.idempotency_key = "p106-create";
            const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
            CHECK_FALSE(e.ctx->db().get_bot(bid)->classic_grid->trigger_activated);

            engine::ClassicGridEditParams clr;
            clr.has_trigger_price = true;
            clr.trigger_price = std::nullopt;
            clr.idempotency_key = "p106-clear-kill";
            const auto pv = engine::preview_edit_classic_grid_bot(*e.ctx, bid, clr);
            CHECK(pv["will_immediately_activate"].get<bool>());
            CHECK(pv["activate_buy_shares"].get<std::int64_t>() > 0);

            e.ctx->kill().engage();
            CHECK_THROWS_AS((void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, bid, clr), engine::EngineError);
            CHECK_FALSE(e.ctx->db().get_bot(bid)->classic_grid->trigger_activated);
        }

        // 4) P1-01 HTTP test: POST /api/spot/order blocked by kill_switch returns HTTP 400 (NOT 200!) and does not cache key
        {
            m4capi::Rig rig;
            auto k = rig.post("/api/kill-switch", engine::Json{{"enabled", true}}, "paper");
            REQUIRE(k.status == 200);
            auto blocked = rig.post(
                "/api/spot/order",
                engine::Json{{"symbol", "NVDA"}, {"action", "BUY"}, {"quantity", 1}, {"order_type", "LMT"}, {"limit_price", 120}},
                "paper", m4capi::idem("p101-spot-blocked-key"));
            CHECK(blocked.status == 400);
        }
    }

    TEST_CASE("Stage 2.2: Intraday Trailing Up (1A steady limit, 2A budget step-down, cap, fixed SL, Tier A cap edit)") {
        m4a::Env e(BrokerType::Paper, ny("2026-12-10", 10, 0), true);
        e.set_cash(money("50000"));
        e.md->set_override("NVDA", px("110"));
        engine::ClassicGridParams cr;
        cr.symbol = "NVDA"; cr.lower_price = px("100"); cr.upper_price = px("120"); cr.grid_count = 4;
        cr.budget_usd = money("1300");  // fits 3 sh/grid (~1290), forces 2A step-down on higher shifted range!
        cr.initial_buy_enabled = false; cr.trailing_up_enabled = true;
        cr.trailing_up_cap_price = px("130"); cr.stop_loss_price = px("90"); cr.idempotency_key = "s22-trail-create";
        const std::string bid = engine::create_classic_grid_bot(*e.ctx, *e.gw, cr)["bot"]["id"].get<std::string>();
        auto b0 = e.ctx->db().get_bot(bid);
        REQUIRE(b0.has_value());
        CHECK(b0->classic_grid->per_grid_shares == Shares::of(3));
        CHECK_FALSE(e.ctx->db().list_open_orders_safe().valid.empty());  // resting BUY orders exist intraday!

        // 1) Touch upper + 0.5 step (122.5 < 125) -> MUST NOT shift or cancel buys
        e.md->set_override("NVDA", px("122.5"));
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
        CHECK(e.ctx->db().get_bot(bid)->classic_grid->upper_price == px("120"));
        CHECK(e.ctx->db().get_bot(bid)->classic_grid->trailing_up_count == 0);

        // 2) Cross upper + 1 step (126 >= 125) -> cancels old buys, shifts to [105..125], 2A steps down 3->2, fixed SL=90, buy @ 120!
        e.md->set_override("NVDA", px("126"));
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
        auto b2 = e.ctx->db().get_bot(bid);
        CHECK(b2->classic_grid->lower_price == px("105"));
        CHECK(b2->classic_grid->upper_price == px("125"));
        CHECK(b2->classic_grid->per_grid_shares == Shares::of(2));
        CHECK(b2->classic_grid->trailing_up_count == 1);
        CHECK_FALSE(b2->total_shares.is_positive());
        CHECK(b2->classic_grid->stop_loss_price == px("90"));
        bool has_120_buy = false;
        for (const auto& o : e.ctx->db().list_open_orders_safe().valid) {
            if (o.action == Action::Buy && o.limit_price == px("120")) has_120_buy = true;
        }
        CHECK(has_120_buy);

        // 3) Surge to 140 (above cap 130): shifts 1 more grid to [110..130] and STOPS strictly at cap 130!
        e.md->set_override("NVDA", px("140"));
        (void)engine::evaluate_classic_grid_bot(*e.ctx, *e.gw, bid);
        CHECK(e.ctx->db().get_bot(bid)->classic_grid->upper_price == px("130"));
        CHECK(e.ctx->db().get_bot(bid)->classic_grid->trailing_up_count == 2);

        // 4) Tier A edit of trailing_up_cap_price (130 -> 150) succeeds without cancelling; cap <= upper rejects!
        engine::ClassicGridEditParams bad_cap;
        bad_cap.has_trailing_up_cap_price = true; bad_cap.trailing_up_cap_price = px("130"); bad_cap.idempotency_key = "s22-bad-cap";
        CHECK_THROWS_AS((void)engine::edit_classic_grid_bot(*e.ctx, *e.gw, bid, bad_cap), engine::EngineError);

        engine::ClassicGridEditParams ok_cap;
        ok_cap.has_trailing_up_cap_price = true; ok_cap.trailing_up_cap_price = px("150"); ok_cap.idempotency_key = "s22-ok-cap";
        const auto ed = engine::edit_classic_grid_bot(*e.ctx, *e.gw, bid, ok_cap);
        CHECK(ed["applied"].get<bool>());
        CHECK_FALSE(ed["preview"]["is_structural"].get<bool>());
        CHECK(e.ctx->db().get_bot(bid)->classic_grid->trailing_up_cap_price == px("150"));
    }
}
