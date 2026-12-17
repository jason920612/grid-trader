// M4-Fix-1 red-team audit wave 1 regressions - group A (money / orders):
//   P0-1  a TW MKT BUY reserves its upper bound (never NT$0): persisted reservation price, legacy limit-less rows,
//         fail-closed gate on an unpriceable row, no fill booked at a price <= 0, queued MKT budget at the chase bound
//   P0-2  an idempotent retry of an off-hours manual bot order replays (never a second queued intent); kind mismatch 409
//   P1-7  an intraday broker-app cancel / an operator mark_cancelled is never re-queued as an intent
//   P1-12 tentative fill-price correction of custom-ETF legs and ETF-bot orders moves cash / basis / PnL / skim exactly
//   P2-1  the gateway kill check fails CLOSED on a SQLite read error
//   P2-4  order ids carry 96 CSPRNG bits
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"

#include "engine/cash_gate.hpp"
#include "engine/intents.hpp"
#include "engine/order_updates.hpp"
#include "engine/reservations.hpp"
#include "engine/review_resolution.hpp"
#include "engine/spot_orders.hpp"
#include "engine/tentative_price.hpp"
#include "storage/idempotency.hpp"
#include "storage/settings_writer.hpp"

#include <regex>
#include <set>

using namespace m4b;
using core::Action;
using core::OrderStatus;

namespace {

storage::OrderRecord saved_order(Env& e, const std::string& id, Action a, std::int64_t qty, storage::OrderKind kind, const char* limit,
                                 OrderStatus st) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "B-" + id;
    o.broker_type = e.settings.broker_type;
    o.leg_type = storage::LegType::Spot;
    o.symbol = "2330";
    o.action = a;
    o.order_type = kind;
    o.tif = storage::TifType::Rod;
    o.quantity = Shares::of(qty);
    if (limit != nullptr) o.limit_price = px(limit);
    o.status = st;
    o.submitted_et_date = "2026-12-08";
    o.created_at = core::format_iso_utc(tpe("2026-12-08", 9));
    o.updated_at = e.ctx->now_iso();
    return e.ledger->save_order(o);
}

broker::BrokerTradeStatus trade(const storage::OrderRecord& o, broker::TradeStatus st, std::int64_t filled, std::optional<Px> avg) {
    broker::BrokerTradeStatus t;
    t.broker_order_id = o.broker_order_id;
    t.symbol = o.symbol;
    t.action = o.action;
    t.has_action = true;
    t.trade_date_ymd = o.effective_et_date.value_or(o.submitted_et_date.value_or("2026-12-08"));
    t.status = st;
    t.order_qty = o.quantity;
    t.filled_qty = Shares::of(filled);
    t.avg_fill_price = avg;
    if (avg) t.exact_avg_fill_price = core::Ratio::from_raw(core::checked_mul(avg->raw(), core::Ratio::kScale / core::Px::kScale));
    return t;
}

engine::FeeQuote fees_of(Env& e, const storage::OrderRecord& o, Action a, std::int64_t qty, const char* price) {
    engine::FeeArgs fa;
    fa.exclude_order_id = o.id;
    const storage::AppSettings s = e.ctx->settings();
    return e.ctx->calc_fees(a, Shares::of(qty), px(price), o.symbol, fa, &s);
}

}  // namespace

TEST_SUITE("m4fix1.p0_1_mkt_reservation") {
    TEST_CASE("TW MKT BUY persists its limit-up reservation price: a second BUY is cash-gated by it (never NT$0)") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.mock->limits = {px("900"), px("1100")};
        set_quote(e, "2330", "1000");
        e.set_cash(money("1500000"));
        const auto mkt = submit(e, draft("2330", Action::Buy, 1000, nullptr, storage::OrderKind::Mkt, storage::TifType::Rod));
        REQUIRE(mkt.kind == engine::SubmitKind::Submitted);
        REQUIRE(e.mock->placed.size() == 1);
        CHECK_FALSE(e.mock->placed[0].limit_price.has_value());  // the broker still receives a MARKET order
        const auto row = e.ledger->get_order_by_id(mkt.order.id);
        REQUIRE(row);
        CHECK(row->limit_price == px("1100"));            // today's contract limit-up (the reservation price)
        CHECK(row->notional_usd == money("1100000"));
        const auto res = engine::buy_reservations(*e.ctx, e.settings, {}, true);
        CHECK(res.unpriced_buys == 0);
        CHECK(res.all >= money("1100000"));
        // 1,500,000 - 1,100,000 reserved < 1,000,000 + fees: the second BUY must be refused before the broker
        const auto lmt = submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod));
        CHECK(lmt.kind == engine::SubmitKind::Blocked);
        CHECK(lmt.block_code == std::optional<engine::BlockCode>(engine::BlockCode::InsufficientCash));
        CHECK(e.mock->place_calls == 1);
    }

    TEST_CASE("a legacy limit-less MKT BUY row: priced from its notional / reference, unpriceable -> the gate fails closed") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("5000000"));
        auto legacy = saved_order(e, "ord-legacy-mkt", Action::Buy, 1000, storage::OrderKind::Mkt, nullptr, OrderStatus::Submitted);
        // no limit, no notional, no quote, no contract limits: it can NOT be priced -> never reserved at 0
        auto res = engine::buy_reservations(*e.ctx, e.settings, {}, true);
        CHECK(res.unpriced_buys == 1);
        e.mock->quotes["2317"] = px("1000");  // 2317 is quotable (passes fat-finger guard); legacy 2330 stays unpriceable
        const auto blocked = submit(e, draft("2317", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod));
        CHECK(blocked.kind == engine::SubmitKind::Blocked);
        CHECK(blocked.block_code == std::optional<engine::BlockCode>(engine::BlockCode::BalanceUnavailable));
        CHECK(e.mock->place_calls == 0);
        // the persisted pre-write notional prices it (and the remaining shares pro rata)
        legacy.notional_usd = money("1050000");
        e.ledger->save_order(legacy);
        res = engine::buy_reservations(*e.ctx, e.settings, {}, true);
        CHECK(res.unpriced_buys == 0);
        CHECK(res.all >= money("1050000"));
        // a live reference above it wins (conservative upper bound)
        e.mock->limits = {px("950"), px("1150")};
        res = engine::buy_reservations(*e.ctx, e.settings, {}, true);
        CHECK(res.all >= money("1150000"));
        const auto ok = submit(e, draft("2317", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod));
        CHECK(ok.kind == engine::SubmitKind::Submitted);
    }

    TEST_CASE("a fill without a price is never booked at 0: refused to review, or booked tentatively at the reservation price") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("5000000"));
        const auto legacy = saved_order(e, "ord-noprice", Action::Buy, 1000, storage::OrderKind::Mkt, nullptr, OrderStatus::Submitted);
        const auto ev = engine::process_single_order_update(*e.ctx, trade(legacy, broker::TradeStatus::Filled, 1000, std::nullopt));
        REQUIRE(ev);
        CHECK(ev->type == "order_needs_review");
        const auto row = e.ledger->get_order_by_id(legacy.id);
        CHECK(row->status == OrderStatus::NeedsReview);
        CHECK(row->filled_quantity == Shares{});
        CHECK(e.ledger->list_order_fills(legacy.id).empty());
        CHECK_FALSE(e.ledger->get_manual_position("2330").has_value());
        CHECK(e.ctx->pools().broker_cash_usd == money("5000000"));
        // a price of 0 is "no price" too
        const auto zero = saved_order(e, "ord-zeroprice", Action::Buy, 1000, storage::OrderKind::Mkt, nullptr, OrderStatus::Submitted);
        (void)engine::process_single_order_update(*e.ctx, trade(zero, broker::TradeStatus::Filled, 1000, Px{}));
        CHECK(e.ledger->get_order_by_id(zero.id)->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->list_order_fills(zero.id).empty());
        // the gateway-persisted reservation price is booked TENTATIVELY and corrected once the deal price arrives
        const auto mkt = saved_order(e, "ord-refprice", Action::Buy, 1000, storage::OrderKind::Mkt, "1100", OrderStatus::Submitted);
        (void)engine::process_single_order_update(*e.ctx, trade(mkt, broker::TradeStatus::Filled, 1000, std::nullopt));
        auto booked = *e.ledger->get_order_by_id(mkt.id);
        CHECK(booked.status == OrderStatus::Filled);
        CHECK(booked.fill_price == std::optional<Px>(px("1100")));
        CHECK(booked.tentative_fill_price);
        const Money cash_tentative = e.ctx->pools().broker_cash_usd;
        const auto corr = engine::process_single_order_update(*e.ctx, trade(mkt, broker::TradeStatus::Filled, 1000, px("1005")));
        REQUIRE(corr);
        CHECK(corr->type == "order_price_corrected");
        booked = *e.ledger->get_order_by_id(mkt.id);
        CHECK(booked.fill_price == std::optional<Px>(px("1005")));
        CHECK_FALSE(booked.tentative_fill_price);
        CHECK(e.ctx->pools().broker_cash_usd > cash_tentative + money("90000"));  // 95,000 gross back (less fee delta)
    }

    TEST_CASE("an unfilled reservation without fill rows cannot be repriced for a refund") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        auto o = saved_order(e, "ord-reserved", Action::Buy, 1000, storage::OrderKind::Lmt, "1000", OrderStatus::Submitted);
        o.notional_usd = money("1000000");
        o.fee_usd = money("1425");
        e.ledger->save_order(o);
        const auto cash = e.ctx->pools().broker_cash_usd;
        CHECK_THROWS_AS(engine::apply_tentative_price_correction(*e.ctx, o, px("990")), engine::UnreconstructiblePriceCorrRollback);
        CHECK(e.ctx->pools().broker_cash_usd == cash);
        CHECK(e.ledger->get_order_by_id(o.id).value().notional_usd == money("1000000"));
    }

    TEST_CASE("a fee estimate cannot fund a price correction or validate an unbooked fill fee") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("5000000"));
        auto o = saved_order(e, "ord-zero-fee", Action::Buy, 1000, storage::OrderKind::Lmt, "1000", OrderStatus::Submitted);
        auto first = trade(o, broker::TradeStatus::Filled, 1000, px("1000"));
        first.price_is_tentative = true;
        REQUIRE(engine::process_single_order_update(*e.ctx, first, Money{}));
        o = e.ledger->get_order_by_id(o.id).value();
        const auto rows = e.ledger->list_order_fills(o.id);
        REQUIRE(rows.size() == 1);
        REQUIRE(rows.front().fee_usd == Money{});
        REQUIRE(o.booked_fee_usd == Money{});
        o.fee_usd = money("17");
        e.ledger->save_order(o);
        const auto cash = e.ctx->pools().broker_cash_usd;
        const auto official = trade(o, broker::TradeStatus::Filled, 1000, px("990"));
        SUBCASE("only the gross difference is refunded") {
            REQUIRE(engine::process_single_order_update(*e.ctx, official, Money{}));
            CHECK(e.ctx->pools().broker_cash_usd == cash + money("10000"));
            CHECK(e.ledger->get_order_by_id(o.id).value().fee_usd == Money{});
        }
        SUBCASE("a forged fee matching the estimate is quarantined") {
            const auto& f = rows.front();
            REQUIRE(e.ledger->update_order_fill_amounts(f.id, f.fill_price, f.notional_usd, o.fee_usd));
            (void)engine::process_single_order_update(*e.ctx, official, Money{});
            const auto after = e.ledger->get_order_by_id(o.id).value();
            CHECK(after.status == OrderStatus::NeedsReview);
            CHECK(after.tentative_fill_price);
            CHECK(e.ctx->pools().broker_cash_usd == cash);
            CHECK(e.ledger->list_order_fills(o.id).at(0).fee_usd == o.fee_usd);
        }
    }

    TEST_CASE("an off-hours TW MKT BUY is queued with its budget at the gap-chase bound, not the bare quote") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 7), false);
        set_quote(e, "2330", "1000");
        e.set_cash(money("5000000"));
        engine::ManualOrderRequest r;
        r.symbol = "2330";
        r.action = Action::Buy;
        r.quantity = Shares::of(1000);
        r.order_type = storage::OrderKind::Mkt;
        r.tif = storage::TifType::Rod;
        const auto j = engine::place_spot_order(*e.ctx, *e.gw, r);
        REQUIRE(j.value("queued", false));
        const auto q = e.ledger->list_compensation_orders(std::string("queued"));
        REQUIRE(q.size() == 1);
        // 1000 x 1.02 x 1.003 = 1023.06 -> tick 5 up = 1025 per share (Python _queued_mkt_buy_reserve_price)
        CHECK(q[0].budget_cap_usd >= money("1025000"));
        CHECK(q[0].original_trigger_price == px("1000"));  // the gap guard still measures from the real reference
    }
}

TEST_SUITE("m4fix1.p1_7_cancel_roll") {
    TEST_CASE("an intraday broker-app cancel ends the intent: never rolled at or after the close") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        const auto o = saved_order(e, "ord-appcxl", Action::Buy, 1000, storage::OrderKind::Lmt, "950", OrderStatus::Submitted);
        const auto ev = engine::process_single_order_update(*e.ctx, trade(o, broker::TradeStatus::Cancelled, 0, std::nullopt));
        REQUIRE(ev);
        CHECK(ev->type == "order_cancelled");
        CHECK_FALSE(ev->payload.contains("intent_rolled"));
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::Cancelled);
        e.clock.set_utc_ms(tpe("2026-12-08", 14, 30));  // the session is closed now: the sync step must still not roll it
        CHECK(engine::sync_intent_orders(*e.ctx).empty());
        CHECK(e.ledger->list_compensation_orders(std::string("queued")).empty());
        e.clock.set_utc_ms(tpe("2026-12-09", 9));
        CHECK(engine::sync_intent_orders(*e.ctx).empty());
        CHECK(e.ledger->list_compensation_orders(std::string("queued")).empty());
    }

    TEST_CASE("a broker cancel that arrives after the close is a natural expiry: the intent rolls once, on arrival") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 13, 29), false);
        const auto o = saved_order(e, "ord-closecxl", Action::Buy, 1000, storage::OrderKind::Lmt, "950", OrderStatus::Submitted);
        // M5-Fix P1-C: prove the order was still working within 60 s of the 13:30 close (distinguishing natural close expiry
        // from an intraday broker-app cancel while the backend was offline).
        engine::stamp_intent_seen_working(*e.ctx, o);
        e.clock.set_utc_ms(tpe("2026-12-08", 14, 30));
        const auto ev = engine::process_single_order_update(*e.ctx, trade(o, broker::TradeStatus::Cancelled, 0, std::nullopt));
        REQUIRE(ev);
        CHECK(ev->type == "order_cancelled");
        CHECK(ev->payload.contains("intent_rolled"));
        const auto q = e.ledger->list_compensation_orders(std::string("queued"));
        REQUIRE(q.size() == 1);
        CHECK(q[0].id == "intent-ord-closecxl-d1");
        CHECK(q[0].target_et_date == std::optional<std::string>("2026-12-09"));
        CHECK(engine::sync_intent_orders(*e.ctx).empty());  // never twice
        CHECK(e.ledger->list_compensation_orders(std::string("queued")).size() == 1);
    }

    TEST_CASE("an operator mark_cancelled sets user_cancel_requested and is never re-queued") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 14, 30), false);
        const auto o = saved_order(e, "ord-review", Action::Buy, 1000, storage::OrderKind::Lmt, "950", OrderStatus::NeedsReview);
        engine::ReviewRequest rq;
        rq.order_id = o.id;
        rq.action = engine::ReviewAction::MarkCancelled;
        const auto j = engine::resolve_review_order(*e.ctx, rq);
        CHECK(j.value("ok", false));
        const auto row = *e.ledger->get_order_by_id(o.id);
        CHECK(row.status == OrderStatus::Cancelled);
        CHECK(row.user_cancel_requested);
        CHECK(engine::sync_intent_orders(*e.ctx).empty());
        CHECK(e.ledger->list_compensation_orders(std::string("queued")).empty());
    }
}

TEST_SUITE("m4fix1.p1_12_etf_tentative") {
    TEST_CASE("custom-ETF leg: a tentative BUY price correction moves cash, constituent basis / avg and fees exactly") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("5000000"));
        storage::CustomEtf etf;
        etf.id = "etf-fix1";
        etf.ticker = "FIXA";
        etf.name = "Fix ETF";
        etf.broker_mode = e.settings.broker_type;
        storage::EtfConstituent c;
        c.symbol = "2330";
        c.target_weight_pct = Ratio::from_units(100);
        c.shares = Shares::of(1000);
        c.avg_cost = px("1000");
        c.total_cost_basis = money("1001425");
        c.fees_paid_usd = money("1425");
        etf.constituents.push_back(c);
        etf.fees_paid_usd = money("1425");
        etf.created_at = e.ctx->now_iso();
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());
        auto o = saved_order(e, "ord-etf-leg", Action::Buy, 1000, storage::OrderKind::Lmt, "1000", OrderStatus::Filled);
        o.leg_type = storage::LegType::CustomEtf;
        o.bot_id = etf.id;
        o.filled_quantity = Shares::of(1000);
        o.fill_price = px("1000");
        o.legacy_without_fills = true;  // Pre-ledger ETF holding.
        o.tentative_fill_price = true;
        o.notional_usd = money("1000000");
        o.fee_usd = money("1425");
        o.booked_fee_usd = money("1425");
        o = e.ledger->save_order(o);
        const auto nf = fees_of(e, o, Action::Buy, 1000, "990");
        const Money cash_delta = engine::r2(money("1001425") - engine::r2(nf.gross + nf.total_fees));
        const auto ev = engine::apply_tentative_price_correction(*e.ctx, o, px("990"));
        REQUIRE(ev);
        CHECK(ev->type == "order_price_corrected");
        CHECK(cash_delta.is_positive());
        CHECK(e.ctx->pools().broker_cash_usd == money("5000000") + cash_delta);
        const auto after = *e.ledger->get_custom_etf(etf.id);
        REQUIRE(after.constituents.size() == 1);
        CHECK(after.constituents[0].avg_cost == px("990"));
        CHECK(after.constituents[0].total_cost_basis == money("1001425") - cash_delta);
        CHECK(after.constituents[0].fees_paid_usd == engine::r2(nf.total_fees));
        CHECK(after.fees_paid_usd == engine::r2(nf.total_fees));
        const auto row = *e.ledger->get_order_by_id(o.id);
        CHECK(row.fill_price == std::optional<Px>(px("990")));
        CHECK_FALSE(row.tentative_fill_price);
    }

    TEST_CASE("ETF bot: a tentative SELL price correction books realized PnL, skim and an audit row") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("5000000"), money("20000"));
        storage::BotConfig b;
        b.id = "bot-etfx-fix1";
        b.name = "ETF 機器人";
        b.symbol = "FIXB";
        b.broker_mode = e.settings.broker_type;
        b.custom_etf_id = "etf-src-fix1";
        b.budget_usd = money("1000000");
        b.skim_ratio_pct = Ratio::from_units(50);
        b.realized_profit_usd = money("10000");
        b.skimmed_profit_usd = money("5000");
        storage::EtfConstituent row;
        row.symbol = "2330";
        row.target_weight_pct = Ratio::from_units(100);
        b.etf_constituents.push_back(row);
        b.tranches.clear();
        e.ledger->save_bot(b, e.ctx->now_iso());
        auto o = saved_order(e, "ord-etfbot-sell", Action::Sell, 1000, storage::OrderKind::Lmt, "1000", OrderStatus::Filled);
        o.leg_type = storage::LegType::TpTier;
        o.leg_index = 1;
        o.bot_id = b.id;
        o.filled_quantity = Shares::of(1000);
        o.fill_price = px("1000");
        o.legacy_without_fills = true;  // Pre-ledger ETF holding.
        o.tentative_fill_price = true;
        const auto of = fees_of(e, o, Action::Sell, 1000, "1000");
        o.notional_usd = of.gross;
        o.fee_usd = of.total_fees;
        o.booked_fee_usd = of.total_fees;
        o.booked_realized_profit_usd = money("10000");
        o.booked_skimmed_profit_usd = money("5000");
        o = e.ledger->save_order(o);
        const auto nf = fees_of(e, o, Action::Sell, 1000, "1010");
        const Money cash_delta = engine::r2(engine::r2(nf.gross - nf.total_fees) - engine::r2(of.gross - of.total_fees));
        const Money skim = engine::r2(engine::pct_of_2dp(money("10000") + cash_delta, Ratio::from_units(50)) - money("5000"));
        // Realized P&L alone does not establish how many shares were owned before a legacy sale.
    CHECK_FALSE(engine::apply_tentative_price_correction(*e.ctx, o, px("1010")));
    CHECK(e.ctx->pools().broker_cash_usd == money("5000000"));
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("20000"));
    CHECK(e.ledger->get_order_by_id(o.id)->tentative_fill_price);
    // With the historical constituent allocation verified, all 1,000 shares qualify for P&L and skim.
    storage::OrderFill opening{"", o.id, o.broker_order_id, o.symbol, "SELL", o.filled_quantity,
                               o.filled_quantity, *o.fill_price, of.gross, of.total_fees, o.created_at};
    opening.owned_qty = o.filled_quantity;
    REQUIRE(e.ledger->record_order_fill(opening));
    o.legacy_without_fills = false;
    o = e.ledger->save_order(o);
    const auto ev = engine::apply_tentative_price_correction(*e.ctx, o, px("1010"));
        REQUIRE(ev);
        CHECK(cash_delta.is_positive());
        CHECK(skim.is_positive());
        const auto pools = e.ctx->pools();
        CHECK(pools.broker_cash_usd == money("5000000") + cash_delta - skim);
        CHECK(pools.skimmed_cash_pool_usd == money("20000") + skim);
        const auto bot = *e.ledger->get_bot(b.id);
        CHECK(bot.realized_profit_usd == money("10000") + cash_delta);
        CHECK(bot.skimmed_profit_usd == money("5000") + skim);
        REQUIRE(bot.etf_constituents.size() == 1);
        CHECK(bot.etf_constituents[0].realized_pnl_usd == cash_delta);
        const auto ord = *e.ledger->get_order_by_id(o.id);
        CHECK(ord.booked_realized_profit_usd == money("10000") + cash_delta);
        CHECK(ord.booked_skimmed_profit_usd == money("5000") + skim);
        bool audited = false;
        for (const auto& l : e.ledger->list_ledger()) {
            if (l.bot_id == b.id && l.tier_label.rfind("成交均價明細校正 2330", 0) == 0) {
                audited = l.realized_profit_usd == cash_delta && l.profit_skimmed_usd == skim;
            }
        }
        CHECK(audited);
    }
}

TEST_SUITE("m4fix1.p2_gateway") {
    TEST_CASE("P2-1: a SQLite read error on the kill flag blocks every order (fail closed)") {
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("5000000"));
        set_quote(e, "2330", "1000");
        e.ledger->db().exec("ALTER TABLE kv_store RENAME TO kv_store_unreadable");
        CHECK(e.ctx->kill().is_active(false));
        const auto out = submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod));
        CHECK(out.kind == engine::SubmitKind::Blocked);
        CHECK(out.block_code == std::optional<engine::BlockCode>(engine::BlockCode::KillSwitch));
        CHECK(e.mock->place_calls == 0);
        e.ledger->db().exec("ALTER TABLE kv_store_unreadable RENAME TO kv_store");
        CHECK_FALSE(e.ctx->kill().is_active(false));
    }

    TEST_CASE("P2-4: order ids are \"ord-\" + 24 CSPRNG hex chars (96 bits) and never collide") {
        const std::regex shape("^ord-[0-9a-f]{24}$");
        std::set<std::string> seen;
        for (int i = 0; i < 10'000; ++i) {
            const std::string id = engine::new_order_id();
            REQUIRE(std::regex_match(id, shape));
            seen.insert(id);
        }
        CHECK(seen.size() == 10'000);
        Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10), false);
        e.set_cash(money("5000000"));
        const auto out = submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod));
        CHECK(std::regex_match(out.order.id, shape));
    }
}

namespace {

// A real AppServer on a manual clock (Saturday 11:00 New York: the US market is closed) with RTH enforced in paper.
struct OffHoursRig {
    m4capi::TempDir data{"fix1a"};
    core::ManualClock clock{ny("2026-12-12", 11), 1'000'000};
    std::unique_ptr<api::AppServer> srv;
    std::uint16_t port{0};

    OffHoursRig() {
        api::AppServerConfig c;
        c.host = "127.0.0.1";
        c.port = 0;
        c.data_dir = data.path();
        c.monitor = false;
        c.offline = true;
        c.sidecars = false;
        c.seed_demo = false;
        c.http_workers = 8;
        c.market_http = std::make_shared<m3test::MockHttp>();
        c.telegram_http = std::make_shared<m3test::MockHttp>();
        c.clock = &clock;
        c.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
        srv = std::make_unique<api::AppServer>(c);
        srv->start();
        port = srv->port();
    }
    ~OffHoursRig() {
        if (srv) srv->stop();
    }
    storage::LedgerDb& ledger() { return srv->context().store.ledger(core::BrokerType::Paper); }
    m4capi::Reply post(const std::string& target, const m4capi::Json& body, const std::string& key) {
        m2test::Headers h = {{"Content-Type", "application/json"}, {"Host", "127.0.0.1"}, {"X-Account-Id", "paper"},
                             {"X-Idempotency-Key", key}};
        m4capi::Reply r;
        r.raw = m2test::request(port, "POST", target, h, body.dump());
        r.status = r.raw.status;
        r.json = r.raw.body.empty() ? m4capi::Json() : m4capi::Json::parse(r.raw.body, nullptr, false);
        return r;
    }
};

}  // namespace

TEST_SUITE("m4fix1.p0_2_manual_bot_replay") {
    TEST_CASE("two identical off-hours manual bot orders queue ONE intent; a key of another kind is 409") {
        OffHoursRig rig;
        const std::string now = core::format_iso_utc(rig.clock.now_utc_ms());
        storage::AppSettings s = rig.srv->context().store.settings_for(core::BrokerType::Paper);
        s.enforce_rth_in_paper = true;
        storage::save_settings(rig.srv->context().store, core::BrokerType::Paper, s, {"enforce_rth_in_paper"}, now);
        storage::BotConfig b;
        b.id = "bot-smh-fix1a";
        b.name = "SMH 測試機器人";
        b.symbol = "SMH";
        b.broker_mode = core::BrokerType::Paper;
        b.budget_usd = money("5000");
        rig.ledger().save_bot(b, now);
        const m4capi::Json body = {{"action", "BUY"}, {"quantity", 2}};
        const auto first = rig.post("/api/bots/" + b.id + "/manual-order", body, "fix1a-manual-key-0001");
        REQUIRE(first.status == 200);
        CHECK(first.json.value("queued", false));
        const auto again = rig.post("/api/bots/" + b.id + "/manual-order", body, "fix1a-manual-key-0001");
        REQUIRE(again.status == 200);
        CHECK(again.json.value("idempotent_replay", false));
        CHECK(again.json["compensation"]["id"] == first.json["compensation"]["id"]);
        CHECK(rig.ledger().list_compensation_orders(std::string("queued")).size() == 1);
        // the engine-level record of the key belongs to another operation -> 409, nothing queued
        m4capi::Json other = m4capi::Json::object();
        other["kind"] = "spot";
        other["result"] = m4capi::Json{{"queued", true}};
        storage::save_idempotency_result(rig.ledger(), "fix1a-manual-key-0002", other, now);
        const auto clash = rig.post("/api/bots/" + b.id + "/manual-order", body, "fix1a-manual-key-0002");
        CHECK(clash.status == 409);
        CHECK(rig.ledger().list_compensation_orders(std::string("queued")).size() == 1);
    }
}
