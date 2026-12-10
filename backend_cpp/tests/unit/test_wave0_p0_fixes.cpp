// Wave 0 Bank-Grade Security Audit P0-1..P0-5 regression suite.
#include "api/auth.hpp"
#include "core/crypto.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_finalize.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/manual_orders.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_guards.hpp"
#include "engine/spot_orders.hpp"
#include "market/odd_lot_pricing.hpp"
#include "storage/data_store.hpp"
#include "m4a_support.hpp"

#include <doctest/doctest.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {

using namespace gt;
using core::Money;
using core::Px;
using core::Ratio;
using m4a::money;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

broker::BrokerAccountBalance tw_balance(Money bank_cash, Money payable = Money{},
                                        std::vector<broker::BrokerSettlement> rows = {}) {
    broker::BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = bank_cash;
    b.total_cash = bank_cash;
    b.pending_payable = payable;
    b.pending_settlement = -payable;
    b.settlement_verified = true;
    b.buy_settlements_prefunded = false;
    b.settlement_rows = std::move(rows);
    return b;
}

storage::OrderFill make_tw_buy_fill(const std::string& id, const std::string& created_at, std::int64_t qty, Px price,
                                    Money notional, Money fee) {
    storage::OrderFill f;
    f.id = id;
    f.order_id = "ord-" + id;
    f.broker_order_id = "brk-" + id;
    f.symbol = "2330";
    f.action = "BUY";
    f.delta_qty = core::Shares::of(qty);
    f.cum_filled_qty = core::Shares::of(qty);
    f.fill_price = price;
    f.notional_usd = notional;
    f.fee_usd = fee;
    f.created_at = created_at;
    return f;
}

}  // namespace

TEST_SUITE("wave0.p0_fixes") {
    TEST_CASE("P0-1: TW T+2 buy cash gate and cash_sync detect external withdrawal and cross-date payables") {
        // Scenario 1: bank=200k, T+0 buy 100k (rec fee 28 -> local=99,972), external withdrawal 100k -> bank=100k, payable=0
        m4a::Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 9, 15), false);
        tw.set_cash(money("99972"));
        tw.ledger->record_order_fill(
            make_tw_buy_fill("s1", "2026-12-08T01:05:00Z", 100, px("1000"), money("100000"), money("28")));
        tw.mock->balance = tw_balance(money("100000"));

        engine::CashGateOptions opt;
        opt.force_refresh_broker = true;
        opt.symbol = "2330";
        const auto g1 = engine::evaluate_buy_cash_gate(*tw.ctx, money("100000"), opt);
        CHECK_FALSE(g1.allowed);
        CHECK(g1.block_code == engine::BlockCode::CashMismatch);
        CHECK(g1.effective_free == money("0"));

        const auto rep1 = engine::build_cash_report(*tw.ctx, tw.ctx->settings(), 0, 0);
        CHECK(rep1.status == "mismatch");
        REQUIRE(rep1.adjusted_diff.has_value());
        CHECK(*rep1.adjusted_diff == money("-100000"));

        // Scenario 2: D-1 external buy 100k settling D+1 (2026-12-09), local already acked to 100k;
        // D day local buy 60k (rec fee 17 -> local=39,983) settling D+2 (2026-12-10);
        // external withdrawal 40k -> bank=160k. Must NOT allow buying or report fake +20k surplus!
        m4a::Env tw2(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 11, 0), false);
        tw2.set_cash(money("39983"));
        tw2.ledger->record_order_fill(
            make_tw_buy_fill("s2", "2026-12-08T02:00:00Z", 60, px("1000"), money("60000"), money("17")));
        broker::BrokerSettlement d1_row;
        d1_row.date = "2026-12-09";
        d1_row.amount = money("-100000");
        d1_row.t_day = 1;
        tw2.mock->balance = tw_balance(money("160000"), money("100000"), {d1_row});

        const auto g2 = engine::evaluate_buy_cash_gate(*tw2.ctx, money("30000"), opt);
        CHECK_FALSE(g2.allowed);
        CHECK(g2.block_code == engine::BlockCode::CashMismatch);
        CHECK(g2.effective_free == money("0"));

        const auto rep2 = engine::build_cash_report(*tw2.ctx, tw2.ctx->settings(), 0, 0);
        CHECK(rep2.status == "mismatch");
        REQUIRE(rep2.adjusted_diff.has_value());
        CHECK(*rep2.adjusted_diff == money("-40000"));

        // Scenario 3 (Normal TW day, NO withdrawal): bank=200k, T+0 buy 100k (rec 28, stat 142 -> local=99,972)
        // Must report matched (no false cash_mismatch!) while reserving statutory 100,142 -> effective_free = 99,858.
        m4a::Env tw3(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 11, 0), false);
        tw3.set_cash(money("99972"));
        tw3.ledger->record_order_fill(
            make_tw_buy_fill("s3", "2026-12-08T02:00:00Z", 100, px("1000"), money("100000"), money("28")));
        tw3.mock->balance = tw_balance(money("200000"));

        const auto rep3 = engine::build_cash_report(*tw3.ctx, tw3.ctx->settings(), 0, 0);
        CHECK(rep3.status == "matched");
        REQUIRE(rep3.adjusted_diff.has_value());
        CHECK(*rep3.adjusted_diff == money("0"));
        const auto g3_ok = engine::evaluate_buy_cash_gate(*tw3.ctx, money("99858"), opt);
        CHECK(g3_ok.allowed);
        CHECK(g3_ok.effective_free == money("99858"));
        const auto g3_over = engine::evaluate_buy_cash_gate(*tw3.ctx, money("99900"), opt);
        CHECK_FALSE(g3_over.allowed);
        CHECK(g3_over.block_code == engine::BlockCode::InsufficientCash);
    }

    TEST_CASE("P0-2: TW live monthly-rebate buys reserve statutory 0.1425% fee in gateway, reservations, and withdrawable") {
        // Default tw_fee_discount=0.2 (2折), buy_cash_buffer_pct=0%.
        // 1,000 shares @ 1,000 = 1,000,000 -> discounted fee 285 (net 1,000,285) vs statutory 1,425 (net 1,001,425).
        m4a::Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 30), false);
        tw.set_cash(money("1000285"));
        tw.mock->quotes["2330"] = px("1000");
        tw.mock->balance = tw_balance(money("1000285"));

        engine::OrderGateway gw(*tw.ctx);
        engine::SubmitIntent in;
        in.draft.symbol = "2330";
        in.draft.action = core::Action::Buy;
        in.draft.order_type = storage::OrderKind::Lmt;
        in.draft.tif = storage::TifType::Rod;
        in.draft.quantity = core::Shares::of(1000);
        in.draft.limit_price = px("1000");
        in.draft.leg_type = storage::LegType::Spot;
        in.origin = engine::OrderOrigin::Spot;

        const auto blocked_out = gw.submit(in);
        CHECK(blocked_out.kind == engine::SubmitKind::Blocked);
        CHECK(blocked_out.block_code == engine::BlockCode::InsufficientCash);

        // Exact statutory cash (1,001,425) IS allowed.
        tw.set_cash(money("1001425"));
        tw.mock->balance = tw_balance(money("1001425"));
        tw.clock.advance_ms(10'001);
        const auto ok_out = gw.submit(in);
        CHECK((ok_out.kind == engine::SubmitKind::Submitted || ok_out.kind == engine::SubmitKind::Filled));

        // Withdrawable on bank=1,200,000 after T+0 buy 1,000,000 (recorded fee 285): must reserve statutory 1,001,425 -> 198,575.
        m4a::Env tw_w(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 11, 30), false);
        tw_w.set_cash(money("199715"));
        tw_w.mock->balance = tw_balance(money("1200000"));
        tw_w.ledger->record_order_fill(
            make_tw_buy_fill("p02", "2026-12-08T02:00:00Z", 1000, px("1000"), money("1000000"), money("285")));
        const auto w = engine::compute_safe_withdrawable(*tw_w.ctx, true);
        CHECK(w["broker_verified"] == true);
        CHECK(w["pending_payable_usd"].get<double>() == doctest::Approx(1001425.0));
        CHECK(w["safe_withdrawable_usd"].get<double>() == doctest::Approx(198575.0));
    }

    TEST_CASE("P0-3: TW intraday odd-lot adjustment NEVER overwrites passive limit orders or breaches price bounds") {
        m4a::Env tw(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 30), false);
        tw.set_cash(money("2000000"));
        tw.mock->quotes["2330"] = px("1000");
        tw.mock->balance = tw_balance(money("2000000"));
        tw.mock->limits = {px("900"), px("1100")};

        broker::OddLotQuote odd;
        odd.ask1 = px("1005");
        odd.bid1 = px("995");
        odd.last = px("1000");
        odd.book_age_ms = 1000;
        odd.trade_age_ms = 1000;
        tw.mock->odd_quotes["2330"] = odd;

        // Direct engine guard check: passive BUY (920 < 1000) stays 920; passive SELL (1080 > 1000) stays 1080.
        CHECK(engine::tw_odd_lot_adjusted_limit(*tw.ctx, core::Action::Buy, core::Shares::of(500), "2330", px("920"), px("1000")) ==
              px("920"));
        CHECK(engine::tw_odd_lot_adjusted_limit(*tw.ctx, core::Action::Sell, core::Shares::of(500), "2330", px("1080"), px("1000")) ==
              px("1080"));
        // Marketable BUY (1000 >= 1000) still lifts to odd ask1 (1005); marketable SELL (1000 <= 1000) still adjusts to bid1 (995).
        CHECK(engine::tw_odd_lot_adjusted_limit(*tw.ctx, core::Action::Buy, core::Shares::of(500), "2330", px("1000"), px("1000")) ==
              px("1005"));
        CHECK(engine::tw_odd_lot_adjusted_limit(*tw.ctx, core::Action::Sell, core::Shares::of(500), "2330", px("1000"), px("1000")) ==
              px("995"));

        // Manual spot passive limit BUY 500 @ 920 (within limit band 900..1100): MUST submit at exact 920, NOT 1005!
        engine::OrderGateway gw(*tw.ctx);
        engine::ManualOrderRequest buy_req;
        buy_req.symbol = "2330";
        buy_req.action = core::Action::Buy;
        buy_req.quantity = core::Shares::of(500);
        buy_req.order_type = storage::OrderKind::Lmt;
        buy_req.limit_price = px("920");
        buy_req.tif = storage::TifType::Rod;
        buy_req.idempotency_key = "p03-buy-passive";
        const auto buy_res = engine::place_spot_order(*tw.ctx, gw, buy_req);
        REQUIRE(buy_res["order"].is_object());
        CHECK(buy_res["order"]["limit_price"].get<double>() == doctest::Approx(920.0));

        // Manual spot passive limit SELL 500 @ 1080: MUST submit at exact 1080, NOT 995!
        storage::ManualPosition pos;
        pos.symbol = "2330";
        pos.shares = core::Shares::of(500);
        pos.avg_cost = px("950");
        pos.total_cost_basis = money("475000");
        tw.ledger->save_manual_position(pos, "2026-12-07T02:00:00Z");

        engine::ManualOrderRequest sell_req;
        sell_req.symbol = "2330";
        sell_req.action = core::Action::Sell;
        sell_req.quantity = core::Shares::of(500);
        sell_req.order_type = storage::OrderKind::Lmt;
        sell_req.limit_price = px("1080");
        sell_req.tif = storage::TifType::Rod;
        sell_req.idempotency_key = "p03-sell-passive";
        const auto sell_res = engine::place_spot_order(*tw.ctx, gw, sell_req);
        REQUIRE(sell_res["order"].is_object());
        CHECK(sell_res["order"]["limit_price"].get<double>() == doctest::Approx(1080.0));

        // ETF bot leg with price_bound = 1000 and odd ask1 = 1005: MUST NOT exceed price_bound!
        storage::BotConfig bot;
        bot.id = "bot-etf-p03";
        bot.name = "TW ETF";
        bot.symbol = "TWAII";
        bot.custom_etf_id = "etf-twaii";
        bot.slippage_limit_pct = ratio("0.5");
        engine::etf::LegArgs la;
        la.kind = storage::LegType::Tranche;
        la.index = 1;
        la.basket_id = "bask-p03";
        la.symbol = "2330";
        la.action = core::Action::Buy;
        la.quantity = core::Shares::of(100);
        la.ref_price = px("1000");
        la.price_bound = px("1000");
        la.note = "bound test";
        std::vector<engine::EngineEvent> evs;
        const auto row = engine::etf::execute_etf_bot_leg(*tw.ctx, gw, bot, la, evs);
        CHECK(row.outcome == "ok");
        CHECK(row.limit_price == px("1000"));
    }

    TEST_CASE("P0-4: Custom ETF bot comp links comp_id, recovers cleanly after crash, and never doubles planned_shares") {
        m4a::Env e(core::BrokerType::Paper, m4a::ny("2026-12-08", 11, 0), true);
        e.set_cash(money("100000"));
        e.md->set_override("NVDA", px("100"));
        e.md->set_override("AVGO", px("100"));

        engine::etf::CreateEtfRequest cr;
        cr.ticker = "AIP04";
        cr.name = "AI P04";
        cr.constituents = {{"NVDA", ratio("50"), "輝達", ""}, {"AVGO", ratio("50"), "博通", ""}};
        const auto etf_j = engine::etf::create_custom_etf(*e.ctx, cr);
        const std::string etf_id = etf_j["id"].get<std::string>();

        storage::BotConfig bot;
        bot.id = "bot-p04";
        bot.name = "ETF Bot P04";
        bot.symbol = "AIP04";
        bot.custom_etf_id = etf_id;
        bot.budget_usd = money("10000");
        bot.slippage_limit_pct = ratio("0.5");
        storage::TrancheState tr;
        tr.index = 1;
        tr.allocated_usd = money("2000");
        tr.etf_basket_id = "bask-p04";
        tr.status = core::TrancheStatus::Submitted;
        storage::EtfBasketLeg l1;
        l1.symbol = "NVDA";
        l1.planned_shares = core::Shares::of(10);
        l1.est_price = px("100");
        tr.etf_legs = {l1};
        bot.tranches = {tr};
        e.ledger->save_bot(bot, e.ctx->now_iso());

        storage::QueuedCompensationOrder comp;
        comp.id = "comp-etf-p04";
        comp.source = storage::CompSource::Bot;
        comp.bot_id = bot.id;
        comp.bot_name = bot.name;
        comp.leg_type = storage::LegType::Tranche;
        comp.leg_index = 1;
        comp.etf_basket_id = "bask-p04";
        comp.custom_etf_id = etf_id;
        comp.symbol = "NVDA";
        comp.action = core::Action::Buy;
        comp.quantity = core::Shares::of(10);
        comp.original_trigger_price = px("100");
        comp.max_chase_pct = ratio("5");
        comp.status = core::CompStatus::Processing;
        comp.is_gap_fill = false;
        comp.created_at = e.ctx->now_iso();
        e.ledger->save_compensation_order(comp, e.ctx->now_iso());

        // Simulate submit succeeding then crashing BEFORE close_etf_comp(Executed).
        engine::OrderGateway gw(*e.ctx);
        engine::etf::LegArgs la;
        la.kind = storage::LegType::Tranche;
        la.index = 1;
        la.basket_id = "bask-p04";
        la.symbol = "NVDA";
        la.action = core::Action::Buy;
        la.quantity = core::Shares::of(10);
        la.ref_price = px("100");
        la.comp_id = comp.id;
        la.idempotency_key = "comp:" + comp.id;
        la.note = "open comp";
        std::vector<engine::EngineEvent> evs;
        const auto row = engine::etf::execute_etf_bot_leg(*e.ctx, gw, bot, la, evs);
        REQUIRE(row.outcome == "ok");

        // Order MUST be linked to comp_id so recover_stuck_processing finalizes it instead of resetting to Queued!
        const auto linked = engine::find_existing_comp_order(*e.ctx, comp.id);
        REQUIRE(linked.has_value());
        CHECK(linked->comp_id == comp.id);
        CHECK(linked->idempotency_key == "comp:" + comp.id + "|0");

        (void)engine::recover_stuck_processing(*e.ctx);
        const auto after_rec = e.ledger->get_compensation_order(comp.id);
        REQUIRE(after_rec.has_value());
        CHECK(after_rec->status == core::CompStatus::Executed);

        // Even if a stale Queued row were re-entered, run_etf_comp + check_open_basket MUST NOT send a second order!
        comp.status = core::CompStatus::Queued;
        e.ledger->save_compensation_order(comp, e.ctx->now_iso());
        const auto orders_before = e.ledger->list_orders(100).size();
        (void)engine::etf::process_etf_bot_compensations(*e.ctx, gw, true);
        CHECK(e.ledger->list_orders(100).size() == orders_before);
        const auto refreshed_bot = e.ledger->get_bot(bot.id);
        REQUIRE(refreshed_bot.has_value());
        CHECK(refreshed_bot->tranches[0].etf_legs[0].planned_shares == core::Shares::of(10));
    }

    TEST_CASE("P0-5: Session signing key isolated from grid_trader.db, 100-year token rejected, POSIX DB 0600") {
        // 1) Token TTL upper bound: reject 100-year forged token even with a valid HMAC signature.
        const core::crypto::Bytes key(32, 0x5A);
        const std::string binding = "pbkdf2_sha256$aa$bb";
        const std::int64_t now_s = 1'800'000'000;
        const auto legit = core::crypto::issue_session_token(key, binding, now_s).value();
        CHECK(core::crypto::verify_session_token(key, binding, legit, now_s));

        const std::int64_t exp_100y = now_s + 100LL * 365 * 86400;
        const std::string payload_100y = std::to_string(exp_100y) + ".forgednonce";
        const std::string sig_100y = core::crypto::hex_encode(
            core::crypto::hmac_sha256(key, core::crypto::bytes_of(binding + "|" + payload_100y)));
        const std::string forged_100y = payload_100y + "." + sig_100y;
        CHECK_FALSE(core::crypto::verify_session_token(key, binding, forged_100y, now_s));

        // 2) Legacy plaintext session_signing_key in grid_trader.db is purged on DataStore open,
        //    AuthService derives signing key from SecretsStore, and old exposed key cannot verify!
        const auto tmp_dir = std::filesystem::temp_directory_path() / "gt_wave0_p05_test";
        std::filesystem::remove_all(tmp_dir);
        std::filesystem::create_directories(tmp_dir);
        const std::string exposed_hex(64, 'a');
        {
            storage::ConfigDb legacy_cfg(tmp_dir / "grid_trader.db", storage::OpenMode::ReadWrite);
            legacy_cfg.set_kv("session_signing_key", exposed_hex, "2026-12-08T00:00:00Z");
            REQUIRE(legacy_cfg.get_kv("session_signing_key").has_value());
        }
        {
            storage::DataStoreOptions opts;
            opts.data_dir = tmp_dir;
            opts.mode = storage::OpenMode::ReadWrite;
            opts.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
            storage::DataStore ds(opts);
            // Legacy plaintext row MUST be purged from grid_trader.db!
            CHECK_FALSE(ds.config().get_kv("session_signing_key").has_value());

            core::ManualClock clk(now_s * 1000);
            api::AuthService auth(ds, clk, opts.env);
            storage::AppSettings s;
            s.access_pin_hash = core::crypto::hash_pin("123456");
            const auto tok = auth.issue_session(s);
            REQUIRE(tok.has_value());
            CHECK(auth.verify_session(s, *tok));
            // Must STILL not write session_signing_key back into grid_trader.db!
            CHECK_FALSE(ds.config().get_kv("session_signing_key").has_value());
            // A token forged using the old exposed grid_trader.db key MUST fail!
            const auto old_key = core::crypto::hex_decode(exposed_hex).value();
            const auto old_tok = core::crypto::issue_session_token(old_key, s.access_pin_hash, now_s).value();
            CHECK_FALSE(auth.verify_session(s, old_tok));
        }
#if !defined(_WIN32)
        struct stat st_db {};
        REQUIRE(::stat((tmp_dir / "grid_trader.db").c_str(), &st_db) == 0);
        CHECK((st_db.st_mode & 077) == 0);
        struct stat st_dir {};
        REQUIRE(::stat(tmp_dir.c_str(), &st_dir) == 0);
        CHECK((st_dir.st_mode & 077) == 0);
#endif
        std::filesystem::remove_all(tmp_dir);
    }
}
