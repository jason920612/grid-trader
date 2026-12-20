// Targeted Bank-Grade Audit (2026-12-15 09:20) P1 Remediation Regression Suite:
// Covers AUD-P1-01 (+ P2-05), AUD-P1-02, AUD-P1-03, AUD-P1-04 (+ P2-10), and AUD-P1-05.
#include "m4b_support.hpp"

#include "broker/shioaji_tw.hpp"
#include "engine/bot_eval_buy.hpp"
#include "engine/bot_evaluate.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/bot_rules.hpp"
#include "engine/broker_health.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/close_out.hpp"
#include "engine/order_gateway.hpp"
#include "engine/order_guards.hpp"
#include "engine/order_sync.hpp"
#include "engine/order_updates.hpp"
#include "engine/reservations.hpp"
#include "engine/review_resolution.hpp"
#include "engine/working_evidence.hpp"
#include "engine/previews.hpp"
#include "engine/spot_orders.hpp"
#include "engine/tw_resting.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include <doctest/doctest.h>

using namespace gt;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;
using m4b::live_quote;
namespace etf = gt::engine::etf;

namespace {

void put_quote(m4a::Env& e, const feeds::Quote& q) {
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    e.mock->full_quotes[q.symbol] = q;
}

feeds::Quote thin_us_quote(const char* sym, const char* price_s, std::int64_t ts_ms) {
    feeds::Quote q = live_quote(sym, price_s, core::Market::US, true, ts_ms);
    q.is_stale = true;  // >60s old print on a healthy live ShioajiUs stream
    q.rth_session_ready = true;
    q.origin = feeds::QuoteOrigin::StreamTick;
    q.source = feeds::QuoteSource::ShioajiUs;
    return q;
}

void add_fill(m4a::Env& e, const std::string& oid, Action act, const std::string& sym, std::int64_t qty,
              const char* price, const char* gross, const char* fee, const std::string& sess_date,
              const std::string& created_iso) {
    storage::OrderRecord o;
    o.id = oid;
    o.broker_order_id = "BRK-" + oid;
    o.broker_type = e.ctx->account();
    o.symbol = sym;
    o.action = act;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = core::market_of(o.broker_type) == core::Market::TW ? storage::TifType::Rod : storage::TifType::Day;
    o.leg_type = storage::LegType::Spot;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = px(price);
    o.fill_price = px(price);
    o.notional_usd = money(gross);
    o.fee_usd = money(fee);
    o.status = OrderStatus::Filled;
    o.submitted_et_date = sess_date;
    o.created_at = created_iso;
    o.updated_at = created_iso;
    e.ledger->save_order(o);

    storage::OrderFill f;
    f.id = "fill-" + oid;
    f.order_id = oid;
    f.broker_order_id = o.broker_order_id;
    f.symbol = sym;
    f.action = act == Action::Buy ? "BUY" : "SELL";
    f.delta_qty = Shares::of(qty);
    f.cum_filled_qty = Shares::of(qty);
    f.fill_price = px(price);
    f.notional_usd = money(gross);
    f.fee_usd = money(fee);
    f.created_at = created_iso;
    e.ledger->record_order_fill(f);
}

}  // namespace

TEST_SUITE("audit.20261215.p1") {
    TEST_CASE("AUD-P1-01 + P2-05: all 6 newly registered critical/reprice events render HTML & critical sets stay 100% formatted") {
        const std::vector<std::string> must_render{
            "broker_unhealthy_alert",
            "broker_recovered_alert",
            "ca_expired_alert",
            "ca_expiry_warning",
            "bot_eval_error",
            "bot_eval_recovered",
            "corrupt_row_quarantined",
            "corrupt_bot_row_detected",
            "corrupt_custom_etf_row_detected",
            "corrupt_manual_position_row_detected",
            "corrupt_order_row_detected",
            "corrupt_comp_row_detected",
            "corrupt_protection_row_detected",
            "startup_recovery_corrupt_orders",
            "open_mkt_reprice_failed",
            "open_mkt_reprice_partial_alert",
            "cash_overdraft_alert",
            "compensation_expired",
            "trailing_stop_unfilled_alert",
            "order_needs_review",
            "unknown_order_bound",
            "late_fill_recovered",
            "reconcile_mismatch_alert",
            "position_protection_blocked",
            "position_protection_failed",
            "kill_switch_engaged",
            "cancel_failed_alert",
            "sell_overfill_alert",
            "order_unknown",
            "compensation_failed",
            "disposition_reserve_failed",
        };
        const auto& sup = notify::supported_event_kinds();
        const std::set<std::string> supported(sup.begin(), sup.end());
        for (const std::string& kind : must_render) {
            INFO("kind=", kind);
            CHECK(supported.count(kind) == 1U);
            const auto html_tw = notify::format_event_telegram_html(
                engine::EngineEvent{kind, engine::Json{{"symbol", "0050"}, {"action", "SELL"}, {"quantity", 10},
                                                       {"sent_quantity", 4}, {"unsent_quantity", 6}, {"reason", "test"}}},
                BrokerType::ShioajiTwLive, "永豐台股實盤");
            REQUIRE(html_tw.has_value());
            CHECK_FALSE(html_tw->empty());
        }
        // P2-05: TelegramNotifier priority queue must protect all critical corrupt/reprice/reconcile/late-fill alerts.
        for (const char* crit : {"corrupt_order_row_detected", "corrupt_comp_row_detected",
                                 "corrupt_protection_row_detected", "startup_recovery_corrupt_orders",
                                 "open_mkt_reprice_failed", "open_mkt_reprice_partial_alert",
                                 "reconcile_mismatch_alert", "late_fill_recovered"}) {
            INFO("crit=", crit);
            CHECK(notify::is_critical_event_kind(crit));
        }
    }

    TEST_CASE("AUD-P1-02: acknowledge_cash_deficit commits TW T=0 confirmation atomically (never writes on failure; returns 200 when T=0 clears deficit)") {
        // 1) Failure atomicity: suspected 0.00 maintenance rejects -> tw_t0_confirmed_dates MUST remain unwritten!
        {
            m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-15", 9, 10), false);
            tw.mock->live_balance_check = true;
            tw.set_cash(money("50000"));
            add_fill(tw, "ord-t0-fail", Action::Buy, "0050", 500, "100.00", "50000.00", "0.00",
                     "2026-12-11", "2026-12-11T01:30:00Z");
            const auto b0 = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", 0}},
                broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/15"}, {"amount", -50000}, {"T", 0}}}),
                tw.ctx->now_ms());
            REQUIRE(b0.has_value());
            tw.mock->balance = *b0;
            CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*tw.ctx, "轉出", true, "k-t0-fail", false, nullptr, nullptr, true),
                            engine::EngineError);
            CHECK_FALSE(tw.ledger->get_kv("tw_t0_confirmed_dates").has_value());
        }

        // 2) T=0 confirmation resolves the apparent deficit -> returns 200 OK (delta=0, tw_t0_confirmed=true), commits KV atomically!
        {
            m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-15", 9, 20), false);
            tw.mock->live_balance_check = true;
            tw.set_cash(money("50000"));  // local already reflects the 50k buy
            add_fill(tw, "ord-t0-clr", Action::Buy, "0050", 500, "100.00", "50000.00", "0.00",
                     "2026-12-11", "2026-12-11T01:30:00Z");
            // Bank ALREADY debited 50k (100k -> 50k), while broker still shows lingering T=0 -50k row before 10:00
            const auto b1 = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", 50000}},
                broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/15"}, {"amount", -50000}, {"T", 0}}}),
                tw.ctx->now_ms());
            REQUIRE(b1.has_value());
            tw.mock->balance = *b1;

            // Without confirm_tw_t0_settled: blocked pending T=0 confirmation, and nothing persisted to confirmed_dates
            CHECK_THROWS_AS((void)engine::acknowledge_cash_deficit(*tw.ctx, "轉出", true, "k-t0-no", false, nullptr, nullptr, false),
                            engine::EngineError);
            CHECK_FALSE(tw.ledger->get_kv("tw_t0_confirmed_dates").has_value());

            // With confirm_tw_t0_settled=true: clears apparent deficit cleanly with 200 OK & zero pool deduction!
            const auto res = engine::acknowledge_cash_deficit(*tw.ctx, "已確認交割", false, "k-t0-ok", false, nullptr, nullptr, true);
            CHECK(res.value("ok", false));
            CHECK(res.value("tw_t0_confirmed", false));
            CHECK(res.value("delta_usd", -1.0) == doctest::Approx(0.0));
            CHECK(tw.ctx->pools().broker_cash_usd == money("50000"));
            REQUIRE(tw.ledger->get_kv("tw_t0_confirmed_dates").has_value());
            CHECK(tw.ledger->get_kv("tw_t0_confirmed_dates")->find("2026-12-15") != std::string::npos);
        }

        // 3) T=0 confirmation + genuine extra withdrawal (-10k) -> commits BOTH confirmed_dates AND pool deduction atomically!
        {
            m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-15", 9, 25), false);
            tw.mock->live_balance_check = true;
            tw.set_cash(money("50000"));
            add_fill(tw, "ord-t0-real", Action::Buy, "0050", 500, "100.00", "50000.00", "0.00",
                     "2026-12-11", "2026-12-11T01:30:00Z");
            const auto b2 = broker::parse_tw_balance(
                broker::FeedJson{{"acc_balance", 40000}},
                broker::FeedJson::array({broker::FeedJson{{"date", "2026/12/15"}, {"amount", -50000}, {"T", 0}}}),
                tw.ctx->now_ms());
            REQUIRE(b2.has_value());
            tw.mock->balance = *b2;
            const auto res = engine::acknowledge_cash_deficit(*tw.ctx, "轉出資金", true, "k-t0-def", false, nullptr, nullptr, true);
            CHECK(res.value("ok", false));
            CHECK(tw.ctx->pools().broker_cash_usd == money("40000"));
            REQUIRE(tw.ledger->get_kv("tw_t0_confirmed_dates").has_value());
            CHECK(tw.ledger->get_kv("tw_t0_confirmed_dates")->find("2026-12-15") != std::string::npos);
        }
    }

    TEST_CASE("AUD-P1-03: US live resting 0-fill BUY allows sync & deficit ack during T+1 window once > 90s past fill") {
        m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-15", 12, 0), false);
        us.mock->live_balance_check = true;
        us.set_cash(money("20000.00"));
        // T+1 BUY fill 2 hours ago (settling 2026-12-16; $1,000 + $1.50 statutory fee = $1,001.50)
        add_fill(us, "ord-us-t1-buy", Action::Buy, "NVDA", 10, "100.00", "1000.00", "1.50",
                 "2026-12-15", core::format_iso_utc(us.clock.now_utc_ms() - 2 * core::kMsPerHour));
        // Clean resting 0-fill grid BUY order (AAPL 10 @ $100)
        storage::OrderRecord rest;
        rest.id = "ord-us-grid-buy";
        rest.broker_order_id = "BRK-GRID-1";
        rest.broker_type = BrokerType::ShioajiLive;
        rest.symbol = "AAPL";
        rest.action = Action::Buy;
        rest.order_type = storage::OrderKind::Lmt;
        rest.tif = storage::TifType::Day;
        rest.leg_type = storage::LegType::Spot;
        rest.quantity = Shares::of(10);
        rest.limit_price = px("100.00");
        rest.notional_usd = money("1000.00");
        rest.fee_usd = money("0.80");
        rest.status = OrderStatus::Submitted;
        rest.created_at = core::format_iso_utc(us.clock.now_utc_ms() - 3600'000);
        rest.updated_at = rest.created_at;
        us.ledger->save_order(rest);

        // User withdrew $3,000 externally -> broker total $18,001.50 (includes $1,001.50 T+1 buy), avail $15,998.50 (earmarks $1,001.50 resting)
        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.settlement_verified = true;
        bal.buy_settlements_prefunded = true;
        bal.total_cash = money("18001.50");
        bal.available_cash = money("15998.50");
        bal.pending_payable = money("1001.50");
        bal.settlement_rows = {broker::BrokerSettlement{"2026-12-16", money("-1001.50"), std::nullopt, "USD"}};
        us.mock->balance = bal;
        broker::BrokerTradeStatus tr;
        tr.broker_order_id = "BRK-GRID-1";
        tr.symbol = "AAPL";
        tr.action = Action::Buy;
        tr.status = broker::TradeStatus::Submitted;
        tr.order_qty = Shares::of(10);
        tr.limit_price = px("100.00");
        tr.order_type = storage::OrderKind::Lmt;
        tr.tif = storage::TifType::Day;
        tr.order_datetime_ms = us.ctx->now_ms();
        us.mock->statuses["BRK-GRID-1"] = tr;

        const auto ack = engine::acknowledge_cash_deficit(*us.ctx, "轉出資金", true, "k-us-t1-ack");
        CHECK(ack.value("ok", false));
        CHECK(us.ctx->pools().broker_cash_usd == money("17000.00"));
    }

    TEST_CASE("AUD-P1-04 + P2-10: TW no-price-band ETFs allow resting grid orders & odd-lot protective MKT BUY, while contract errors still fail closed") {
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-15", 10, 0), false);
        tw.mock->live_balance_check = true;
        tw.set_cash(money("200000"));
        const auto bal_ok = broker::parse_tw_balance(broker::FeedJson{{"acc_balance", 200000}}, broker::FeedJson::array(), tw.ctx->now_ms());
        REQUIRE(bal_ok.has_value());
        tw.mock->balance = *bal_ok;
        put_quote(tw, live_quote("00646", "60.00", core::Market::TW, true, tw.ctx->now_ms()));

        // Contract ready with no price band (foreign ETF 00646: limit_down=nullopt, limit_up=nullopt)
        tw.mock->limits = {std::nullopt, std::nullopt};
        tw.mock->limits_throws = false;
        CHECK(engine::tw_resting_price(*tw.ctx, "00646", px("58.00"), Action::Buy) == std::optional<Px>(px("58.00")));
        CHECK(engine::tw_resting_price(*tw.ctx, "00646", px("68.00"), Action::Sell) == std::optional<Px>(px("68.00")));

        // P2-10: Odd-lot (50 shares) MKT BUY on no-band ETF converts to bounded protective LMT+ROD (preview & place succeed!)
        engine::ManualOrderRequest odd_mkt;
        odd_mkt.symbol = "00646";
        odd_mkt.action = Action::Buy;
        odd_mkt.quantity = Shares::of(50);
        odd_mkt.order_type = storage::OrderKind::Mkt;
        odd_mkt.tif = storage::TifType::Rod;
        odd_mkt.idempotency_key = "idem-00646-odd-mkt";
        const auto prev = engine::preview_spot_order(*tw.ctx, odd_mkt);
        CHECK(prev.at("fees").at("unit_price").get<double>() > 0.0);
        CHECK(prev.value("sufficient_funds", false));
        const auto placed = engine::place_spot_order(*tw.ctx, *tw.gw, odd_mkt);
        CHECK(placed.contains("order"));
        REQUIRE(tw.mock->placed.size() == 1U);
        CHECK(tw.mock->placed[0].order_type == core::OrderType::Lmt);
        CHECK(tw.mock->placed[0].tif == storage::TifType::Rod);

        // Whole-lot (1000 shares) continuous-RTH raw MKT BUY on no-band ETF STILL fails closed (unbounded exchange MKT!)
        engine::ManualOrderRequest whole_mkt = odd_mkt;
        whole_mkt.quantity = Shares::of(1000);
        whole_mkt.idempotency_key = "idem-00646-whole-mkt";
        CHECK_THROWS_AS((void)engine::place_spot_order(*tw.ctx, *tw.gw, whole_mkt), engine::EngineError);

        // Contract NOT ready (broker throws) -> tw_resting_price MUST still fail closed (nullopt)!
        tw.mock->limits_throws = true;
        CHECK_FALSE(engine::tw_resting_price(*tw.ctx, "00646", px("58.00"), Action::Buy).has_value());
        CHECK_FALSE(engine::tw_resting_price(*tw.ctx, "00646", px("68.00"), Action::Sell).has_value());
    }

    TEST_CASE("AUD-P1-05: thin US RTH ShioajiUs stream (61s..15m) unlocks TP1/TP2, grid BUY, immediate first tranche & ETF BUY while blocking Yahoo fallback & HWM drift") {
        // 1) WideGrid holding bot: thin RTH quote aged 120s triggers TP1 SELL, does NOT mutate HWM, and Yahoo fallback still blocked!
        {
            m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-15", 11, 0), false);
            us.settings.strict_live_balance_check = false;
            us.set_cash(money("50000"));
            us.mock->liveness_override = broker::QuoteLiveness{true, 1'000, true, "ok"};
            auto bot = m4b::holding_bot(us, "THIN", 30, "100.00", "110.00");
            bot.status = core::BotStatus::Holding;
            bot.trailing_armed = false;
            bot.tp_tiers[0].status = core::TierStatus::Waiting;
            bot.tp_tiers[0].planned_shares = Shares::of(10);
            bot.tp_tiers[0].filled_shares = Shares{};
            bot.tp_tiers[0].target_price = px("118.00");
            bot = us.ledger->save_bot(bot, us.ctx->now_iso());
            const std::int64_t q_ts = us.clock.now_utc_ms() - 120'000;
            const auto q_thin = thin_us_quote("THIN", "120.00", q_ts);
            put_quote(us, q_thin);

            // Fresh Yahoo quote MUST still fail us_buy_trigger_ok / us_exit_trigger_ok!
            feeds::Quote q_yahoo = live_quote("THIN", "120.00", core::Market::US, true, us.clock.now_utc_ms() - 5'000);
            q_yahoo.source = feeds::QuoteSource::Yahoo;
            CHECK_FALSE(engine::us_buy_trigger_ok(*us.ctx, q_yahoo, us.ctx->session()));
            CHECK_FALSE(engine::us_exit_trigger_ok(*us.ctx, q_yahoo, us.ctx->session()));

            const auto evs = engine::evaluate_bot(*us.ctx, *us.gw, bot.id);
            CHECK_FALSE(evs.empty());
            REQUIRE(us.mock->placed.size() == 1U);
            CHECK(us.mock->placed[0].action == Action::Sell);
            // HWM stays strict (60s): trailing_high_price must remain 110.00, NOT bumped to 120.00!
            CHECK(us.ledger->get_bot(bot.id)->trailing_high_price == px("110.00"));
        }

        // 2) Immediate first tranche on create_bot + grid BUY trigger on thin US RTH stream (120s old)
        {
            m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-15", 11, 5), false);
            us.settings.strict_live_balance_check = false;
            us.set_cash(money("50000"));
            us.mock->liveness_override = broker::QuoteLiveness{true, 1'000, true, "ok"};
            const std::int64_t q_ts = us.clock.now_utc_ms() - 120'000;
            put_quote(us, thin_us_quote("GRID", "100.00", q_ts));

            engine::CreateBotRequest cr;
            cr.symbol = "GRID";
            cr.name = "Thin US Bot";
            cr.budget_usd = money("10000");
            cr.reference_high = px("100.00");
            cr.immediate_first_tranche = true;
            cr.idempotency_key = "idem-thin-bot-1";
            const auto created = engine::create_bot(*us.ctx, *us.gw, cr);
            CHECK(created.first_tranche.event == "order_submitted");
            REQUIRE(us.mock->placed.size() == 1U);
            CHECK(us.mock->placed[0].action == Action::Buy);
        }

        // 3) Running Custom ETF bot triggers BUY on thin US RTH constituent (120s old) without advancing HWM
        {
            m4a::Env us(BrokerType::ShioajiLive, ny("2026-12-15", 11, 10), false);
            us.settings.strict_live_balance_check = false;
            us.set_cash(money("50000"));
            us.mock->liveness_override = broker::QuoteLiveness{true, 1'000, true, "ok"};
            const std::int64_t now = us.clock.now_utc_ms();
            put_quote(us, live_quote("PAVE", "50.00", core::Market::US, true, now));
            put_quote(us, live_quote("GRID", "100.00", core::Market::US, true, now));

            engine::etf::CreateEtfRequest er;
            er.name = "ThinETF";
            er.ticker = "THINETF";
            er.constituents = {{"PAVE", ratio("50"), "", ""}, {"GRID", ratio("50"), "", ""}};
            const auto etf = engine::etf::create_custom_etf(*us.ctx, er);

            engine::CreateBotRequest br;
            br.custom_etf_id = etf.at("id").get<std::string>();
            br.name = "ThinETF Bot";
            br.budget_usd = money("10000");
            br.buy_drops_pct = {ratio("5"), ratio("10"), ratio("20")};
            br.reference_high = px("100.00");
            br.immediate_first_tranche = false;
            const auto made = engine::etf::create_etf_bot(*us.ctx, *us.gw, br);

            // Drop GRID to $90 (NAV ~ 95 <= trigger 95) with a thin 120s-old live ShioajiUs print!
            put_quote(us, thin_us_quote("GRID", "90.00", now - 120'000));
            us.mock->placed.clear();
            const auto evs = engine::etf::evaluate_etf_bot(*us.ctx, *us.gw, made.bot.id);
            CHECK_FALSE(evs.empty());
            CHECK(us.mock->placed.size() >= 2U);  // both constituents bought!
        }
    }

    TEST_CASE("Issue-1: US deal_anomaly NeedsReview auto-recovers cleanly to Filled once clean report arrives") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-17", 14, 32), false);
        e.set_cash(money("22937.67"));

        storage::OrderRecord o;
        o.id = "ord-spcx";
        o.broker_order_id = "0591f686";
        o.broker_type = BrokerType::ShioajiLive;
        o.symbol = "SPCX";
        o.action = Action::Buy;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Day;
        o.leg_type = storage::LegType::Spot;
        o.quantity = Shares::of(40);
        o.limit_price = px("147.85");
        o.status = OrderStatus::NeedsReview;
        o.review_kind = "deal_anomaly";
        o.note = "deal_anomaly";
        o.submitted_et_date = "2026-12-17";
        o.effective_et_date = "2026-12-17";
        o.created_at = e.ctx->now_iso();
        o.updated_at = o.created_at;
        e.ledger->save_order(o);
        e.ledger->set_kv("cancel_observed_qty:ord-spcx", "40", o.created_at);
        e.ledger->set_kv("deals_gross_pending:ord-spcx", "1", o.created_at);
        e.ledger->set_kv("evidence_pending:ord-spcx", "deal_anomaly", o.created_at);

        broker::BrokerTradeStatus clean;
        clean.broker_order_id = "0591f686";
        clean.symbol = "SPCX";
        clean.action = Action::Buy;
        clean.has_action = true;
        clean.order_qty = Shares::of(40);
        clean.order_datetime_ms = e.clock.now_utc_ms();
        clean.status = broker::TradeStatus::Filled;
        clean.filled_qty = Shares::of(40);
        clean.avg_fill_price = px("147.85");
        clean.exact_avg_fill_price = ratio("147.85");
        clean.deals = {broker::BrokerDeal{Shares::of(40), px("147.85"), ratio("147.85"), "r1",
                                          e.clock.now_utc_ms(), 0, ratio("40")}};

        const auto ev = engine::process_single_order_update(*e.ctx, clean, Money{});
        const auto cured = e.ledger->get_order_by_id("ord-spcx").value();
        CHECK(cured.status == OrderStatus::Filled);
        CHECK(cured.review_kind.empty());
        CHECK(cured.filled_quantity == Shares::of(40));
        CHECK(cured.fill_price == px("147.85"));
        CHECK(e.ledger->list_order_fills("ord-spcx").size() == 1U);
        CHECK_FALSE(e.ledger->get_kv("deals_gross_pending:ord-spcx").has_value());
        CHECK_FALSE(e.ledger->get_kv("evidence_pending:ord-spcx").has_value());
        const auto pos = e.ledger->get_manual_position("SPCX");
        REQUIRE(pos.has_value());
        CHECK(pos->shares == Shares::of(40));
        REQUIRE(ev.has_value());
        CHECK(ev->type == "order_filled");
    }

    TEST_CASE("Issue-2: PendingSubmit initial_trade stays Submitted without NeedsReview storm and closes safely") {
        // 1) Initial PendingSubmit on submit keeps Submitted, avoids order_needs_review, then recovers cleanly
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-17", 10, 0), false);
            e.settings.strict_live_balance_check = false;
            e.set_cash(money("100000"));
            put_quote(e, live_quote("2330", "100.00", core::Market::TW, true, e.clock.now_utc_ms()));

            auto ack = m4a::result(broker::OrderOutcome::Submitted, "BRK-PEND");
            auto& init = ack.initial_trade.emplace();
            init.broker_order_id = "BRK-PEND";
            init.symbol = "2330";
            init.action = Action::Buy;
            init.has_action = true;
            init.order_qty = Shares::of(100);
            init.order_datetime_ms = e.clock.now_utc_ms();
            init.status = broker::TradeStatus::Unknown;
            init.status_detail = broker::kPendingSubmit;
            e.mock->results.push_back(ack);

            engine::SubmitIntent in;
            in.draft = m4a::draft("2330", Action::Buy, 100, "100.00");
            in.draft.broker_type = BrokerType::ShioajiTwLive;
            in.draft.tif = storage::TifType::Rod;
            in.draft.leg_type = storage::LegType::Spot;
            in.draft.idempotency_key = "idem-pend-submit-1";

            const auto out = e.gw->submit(in);
            CHECK(out.kind == engine::SubmitKind::Submitted);
            CHECK(out.order.status == OrderStatus::Submitted);
            for (const auto& ev : out.events) {
                CHECK(ev.type != "order_needs_review");
                CHECK(ev.type != "order_unknown");
            }
            const auto saved = e.ledger->get_order_by_id(out.order.id).value();
            CHECK(saved.status == OrderStatus::Submitted);
            CHECK_FALSE(engine::is_affirmatively_working_trade(init));

            // Follow-up PendingSubmit status poll preserves Submitted cleanly without quarantine
            CHECK_FALSE(engine::process_single_order_update(*e.ctx, init, Money{}).has_value());
            CHECK(e.ledger->get_order_by_id(out.order.id)->status == OrderStatus::Submitted);

            // Clean Submitted confirmation succeeds, then Filled settles it
            auto working = init;
            working.status = broker::TradeStatus::Submitted;
            working.status_detail.clear();
            (void)engine::process_single_order_update(*e.ctx, working, Money{});
            CHECK(engine::is_affirmatively_working_trade(working));
            CHECK(e.ledger->get_order_by_id(out.order.id)->status == OrderStatus::Submitted);

            working.status = broker::TradeStatus::Filled;
            working.filled_qty = Shares::of(100);
            working.avg_fill_price = px("100.00");
            working.exact_avg_fill_price = ratio("100.00");
            working.deals = {broker::BrokerDeal{Shares::of(100), px("100.00"), ratio("100.00"), "d1",
                                                e.clock.now_utc_ms(), 0, ratio("100")}};
            (void)engine::process_single_order_update(*e.ctx, working, Money{});
            CHECK(e.ledger->get_order_by_id(out.order.id)->status == OrderStatus::Filled);
        }

        // 2) If still stuck in PendingSubmit after market close, closeout must escalate to NeedsReview (never Expire!)
        {
            m4a::Env e(BrokerType::ShioajiTwLive, tpe("2026-12-17", 14, 0), false);
            storage::OrderRecord o = m4a::draft("2330", Action::Buy, 100, "100.00");
            o.id = "ord-pend-closeout";
            o.broker_order_id = "BRK-PEND2";
            o.broker_type = BrokerType::ShioajiTwLive;
            o.tif = storage::TifType::Rod;
            o.status = OrderStatus::Submitted;
            o.submitted_et_date = "2026-12-17";
            o.effective_et_date = "2026-12-17";
            o.created_at = "2026-12-17T02:00:00Z";  // 10:00 TPE
            o.updated_at = o.created_at;
            e.ledger->save_order(o);

            broker::BrokerTradeStatus pend;
            pend.broker_order_id = "BRK-PEND2";
            pend.symbol = "2330";
            pend.action = Action::Buy;
            pend.has_action = true;
            pend.order_qty = Shares::of(100);
            pend.order_datetime_ms = tpe("2026-12-17", 10, 0);
            pend.status = broker::TradeStatus::Unknown;
            pend.status_detail = broker::kPendingSubmit;
            e.mock->statuses["BRK-PEND2"] = pend;

            const auto evs = engine::run_session_closeout(*e.ctx);
            CHECK_FALSE(evs.empty());
            const auto after = e.ledger->get_order_by_id("ord-pend-closeout").value();
            CHECK(after.status == OrderStatus::NeedsReview);
        }
    }
}

TEST_CASE("2026-12-18 Targeted Audit D11-P1-01 & D12-P1-01: fractional closeout + sync unlock, ETF exits without Yahoo, TW ref splits, create without Yahoo") {
    // 1. D11-P1-01: Fractional fill NeedsReview can resolve on live broker, clears cancel_observed_qty*, and unlocks cash_sync.
    {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-18", 11, 0), false);
        e.set_cash(money("20000"));
        e.mock->live_balance_check = true;
        e.mock->quotes["SMH"] = px("100");
        e.mock->positions = std::vector<broker::BrokerPosition>{};
        broker::BrokerAccountBalance init_bal;
        init_bal.currency = "USD";
        init_bal.available_cash = money("20000");
        init_bal.total_cash = money("20000");
        init_bal.buy_settlements_prefunded = true;
        init_bal.settlement_verified = true;
        e.mock->balance = init_bal;
        auto draft = m4a::draft("SMH", Action::Buy, 10, "100");
        draft.tif = storage::TifType::Day;
        const auto placed = m4a::submit(e, draft);
        REQUIRE(placed.kind == engine::SubmitKind::Submitted);
        const std::string bid = placed.order.broker_order_id;

        broker::BrokerTradeStatus frac;
        frac.broker_order_id = bid;
        frac.symbol = "SMH";
        frac.action = Action::Buy;
        frac.has_action = true;
        frac.order_datetime_ms = e.clock.now_utc_ms();
        frac.status = broker::TradeStatus::Cancelled;
        frac.order_qty = Shares::of(10);
        frac.filled_qty = Shares::of(9);
        frac.has_fractional_fill = true;
        frac.exact_filled_qty = ratio("9.5");
        frac.avg_fill_price = px("100");
        frac.exact_avg_fill_price = ratio("100");
        e.mock->statuses[bid] = frac;
        (void)engine::sync_broker_orders(*e.ctx, true);
        REQUIRE(e.ledger->get_order_by_id(placed.order.id)->status == OrderStatus::NeedsReview);
        CHECK(e.ledger->get_kv("cancel_observed_qty_e8:" + placed.order.id).has_value());

        // Refuses MarkCancelled while 9 integer shares remain unbooked.
        engine::ReviewRequest cxl_early;
        cxl_early.order_id = placed.order.id;
        cxl_early.action = engine::ReviewAction::MarkCancelled;
        CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, cxl_early), engine::EngineError);

        // Operator confirms integer fill 9 via MarkFilled -> succeeds, sets acknowledged_fractional_qty, clears cancel_observed_qty*.
        engine::ReviewRequest mf;
        mf.order_id = placed.order.id;
        mf.action = engine::ReviewAction::MarkFilled;
        mf.filled_quantity = Shares::of(9);
        mf.fill_price = px("100");
        mf.fee = money("1");
        mf.idempotency_key = "frac-mf-1";
        const auto res = engine::resolve_review_order(*e.ctx, mf);
        CHECK(res.at("ok") == true);
        const auto after = e.ledger->get_order_by_id(placed.order.id).value();
        CHECK(after.status == OrderStatus::Cancelled);
        CHECK(after.filled_quantity == Shares::of(9));
        CHECK(after.acknowledged_fractional_qty == ratio("9.5"));
        CHECK_FALSE(e.ledger->get_kv("cancel_observed_qty_e8:" + placed.order.id).has_value());
        CHECK(engine::reserved_quantity(*e.ctx, after) == Shares{});

        broker::BrokerAccountBalance bal;
        bal.currency = "USD";
        bal.available_cash = money("19099");
        bal.total_cash = money("19099");
        bal.buy_settlements_prefunded = true;
        bal.settlement_verified = true;
        e.mock->balance = bal;
        e.mock->all_trades = {frac};
        const auto sync_res = engine::apply_broker_cash_sync(*e.ctx);
        CHECK(sync_res.at("ok") == true);

        // Sub-share 0.5 fill (filled_qty = 0, status = Filled) resolves cleanly via MarkCancelled too.
        auto draft_sub = m4a::draft("SMH", Action::Buy, 1, "100");
        draft_sub.tif = storage::TifType::Day;
        const auto sub = m4a::submit(e, draft_sub);
        REQUIRE(sub.kind == engine::SubmitKind::Submitted);
        broker::BrokerTradeStatus half = frac;
        half.broker_order_id = sub.order.broker_order_id;
        half.status = broker::TradeStatus::Filled;
        half.order_qty = Shares::of(1);
        half.filled_qty = Shares{};
        half.exact_filled_qty = ratio("0.5");
        e.mock->statuses[half.broker_order_id] = half;
        (void)engine::sync_broker_orders(*e.ctx, true);
        engine::ReviewRequest cxl_sub;
        cxl_sub.order_id = sub.order.id;
        cxl_sub.action = engine::ReviewAction::MarkCancelled;
        CHECK(engine::resolve_review_order(*e.ctx, cxl_sub).at("ok") == true);
        CHECK_FALSE(e.ledger->get_kv("cancel_observed_qty_e8:" + sub.order.id).has_value());
    }

    // 2. D12-P1-01: create_custom_etf works without Yahoo divergence lock; held ETF TP1 still exits when nav_ok=false; TW split verification uses Shioaji ref.
    {
        m3test::MockHttp dead_yahoo;
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-18", 11, 0), false);
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::US, 60'000, false, false}, dead_yahoo, e.clock, e.cal);
        e.set_cash(money("50000"));
        e.mock->quotes["NVDA"] = px("100");
        e.mock->quotes["AVGO"] = px("200");
        etf::CreateEtfRequest cr;
        cr.ticker = "NO-YAH";
        cr.name = "No Yahoo Block";
        cr.constituents = {{"NVDA", ratio("50"), "", ""}, {"AVGO", ratio("50"), "", ""}};
        const auto created = etf::create_custom_etf(*e.ctx, cr);
        const std::string etf_id = created.at("id").get<std::string>();

        // Rebuild context with MarketDataProvider having NO split sync -> nav_ok == false, yet TP1 exit MUST fire!
        auto etf_row = e.ledger->get_custom_etf(etf_id).value();
        etf_row.base_prices_date = "2026-12-17";
        etf_row.base_prices_dates = {{"NVDA", "2026-12-17"}, {"AVGO", "2026-12-17"}};
        e.ledger->save_custom_etf(etf_row, e.ctx->now_iso());

        engine::EngineDeps deps;
        deps.account = BrokerType::ShioajiLive;
        deps.ledger = e.ledger.get();
        deps.broker = e.broker;
        deps.clock = &e.clock;
        deps.calendar = &e.cal;
        deps.calendar_rw = &e.cal;
        deps.settings = [&e] { return e.settings; };
        deps.marker_dir = e.dir.path();
        deps.market_data = &md;
        engine::EngineContext etf_ctx(std::move(deps));
        etf_ctx.set_recovery_complete(true);

        storage::BotConfig bot;
        bot.id = "bot-tp-noyah";
        bot.name = "TP No Yahoo";
        bot.symbol = "NO-YAH";
        bot.custom_etf_id = etf_id;
        bot.broker_mode = BrokerType::ShioajiLive;
        bot.strategy_type = storage::StrategyType::WideGrid;
        bot.budget_usd = money("1500");
        bot.status = core::BotStatus::Holding;
        bot.tp1_pct = ratio("10");
        bot.tp2_pct = ratio("20");
        bot.trailing_stop_pct = ratio("10");
        bot.total_shares = Shares::of(15);
        bot.total_cost_basis = money("1500");
        bot.etf_constituents = {
            storage::EtfConstituent{"NVDA", "", "", ratio("50"), Shares::of(10), px("100"), money("1000"), {}, {}},
            storage::EtfConstituent{"AVGO", "", "", ratio("50"), Shares::of(5), px("100"), money("500"), {}, {}},
        };
        storage::TakeProfitTierState t1, t2, t3;
        t1.tier = 1; t1.label = "TP1"; t1.sell_ratio_pct = ratio("33.3"); t1.status = core::TierStatus::Waiting;
        t2.tier = 2; t2.label = "TP2"; t2.sell_ratio_pct = ratio("33.3"); t2.status = core::TierStatus::Waiting;
        t3.tier = 3; t3.label = "T3"; t3.sell_ratio_pct = ratio("33.4"); t3.status = core::TierStatus::Waiting;
        bot.tp_tiers = {t1, t2, t3};
        e.ledger->save_bot(bot, e.ctx->now_iso());

        // +30% gain across holdings (value = 10*130 + 5*260 = 2600 vs cost 1500); splits unverified in md!
        e.mock->quotes["NVDA"] = px("130");
        e.mock->quotes["AVGO"] = px("260");
        engine::OrderGateway gw2(etf_ctx);
        (void)etf::evaluate_etf_bot(etf_ctx, gw2, bot.id);
        CHECK(e.mock->place_calls >= 1);  // TP1 exit executed despite missing Yahoo split history!
    }

    // TW live ETF verification passes with Shioaji reference_price when Yahoo split cache is empty.
    {
        m3test::MockHttp dead_yahoo;
        m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-18", 10, 0), false);
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, dead_yahoo, tw.clock, tw.cal);
        tw.mock->quotes["2330"] = px("1000");
        tw.mock->quotes["2317"] = px("200");
        tw.mock->refs["2330"] = px("1000");
        tw.mock->refs["2317"] = px("200");
        storage::CustomEtf tw_etf;
        tw_etf.id = "etf-tw-1";
        tw_etf.ticker = "TW-SEMI";
        tw_etf.broker_mode = BrokerType::ShioajiTwLive;
        tw_etf.base_nav = px("100");
        tw_etf.base_prices_date = "2026-12-17";
        tw_etf.base_prices = {{"2330", px("1000")}, {"2317", px("200")}};
        tw_etf.base_prices_dates = {{"2330", "2026-12-17"}, {"2317", "2026-12-17"}};
        tw_etf.constituents = {
            storage::EtfConstituent{"2330", "", "", ratio("50"), {}, {}, {}, {}, {}},
            storage::EtfConstituent{"2317", "", "", ratio("50"), {}, {}, {}, {}, {}},
        };
        engine::EngineDeps deps;
        deps.account = BrokerType::ShioajiTwLive;
        deps.ledger = tw.ledger.get();
        deps.broker = tw.broker;
        deps.clock = &tw.clock;
        deps.calendar = &tw.cal;
        deps.calendar_rw = &tw.cal;
        deps.settings = [&tw] { return tw.settings; };
        deps.marker_dir = tw.dir.path();
        deps.market_data = &md;
        engine::EngineContext tw_ctx(std::move(deps));
        const etf::QuoteMap qmap{{"2330", tw.mock->get_quote("2330")}, {"2317", tw.mock->get_quote("2317")}};
        const auto nav = etf::evaluate_virtual_nav(tw_ctx, tw_etf, qmap);
        CHECK_FALSE(nav.held);
        CHECK(nav.unverified.empty());
    }
}
