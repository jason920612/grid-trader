// Ledger-compensated settlement fallback regression suite:
// Verifies strict 4-pillar eligibility (balance + trades + positions + clean ledger), exact US prefunded
// balance/withdrawable/auto-sync/deficit-ack math (including real SinoPac 0.15% limit-price earmark headroom),
// pre-open T-1 buy/sell handling, fail-closed rejections on every anomaly, TW conservative boundaries, and
// Rule 6 30s active recovery once settlements() comes back online.
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/log.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/monitor.hpp"
#include "engine/reconcile.hpp"
#include "engine/settlement_fallback.hpp"
#include "m4a_support.hpp"

#include <doctest/doctest.h>

#include <string>
#include <vector>

namespace {

using namespace gt;
using core::BrokerType;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using engine::Json;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

broker::FeedJson parse_j(std::string_view s) { return feeds::parse_feed_json(s); }

broker::BrokerPosition make_pos(const std::string& sym, std::int64_t qty, const char* avg_p,
                                Ratio frac = Ratio{}) {
    broker::BrokerPosition bp;
    bp.symbol = sym;
    bp.quantity = Shares::of(qty);
    bp.avg_price = px(avg_p);
    bp.last_price = px(avg_p);
    bp.fractional_quantity = frac;
    return bp;
}

broker::BrokerAccountBalance make_us_outage_bal(const char* avail, const char* total, bool malformed = false) {
    broker::BrokerAccountBalance b;
    b.currency = "USD";
    b.available_cash = money(avail);
    b.total_cash = money(total);
    b.buy_settlements_prefunded = true;
    b.settlement_verified = false;
    b.settlement_payload_malformed = malformed;
    b.settlement_error = malformed ? "第 1 筆交割列缺少有效金額欄位" : "ServerError: settlements: code: 502, detail: GTRA";
    return b;
}

broker::BrokerAccountBalance make_tw_outage_bal(const char* bank, bool malformed = false) {
    broker::BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = money(bank);
    b.total_cash = money(bank);
    b.buy_settlements_prefunded = false;
    b.settlement_verified = false;
    b.settlement_payload_malformed = malformed;
    b.settlement_error = malformed ? "券商回傳非陣列格式" : "ServerError: settlements: code: 502";
    return b;
}

void add_buy_fill(m4a::Env& e, const std::string& oid, const std::string& broker_id, const std::string& sym,
                  std::int64_t qty, const char* limit_p, const char* fill_p, const char* notional, const char* fee,
                  const std::string& session_date, const std::string& ts_iso) {
    storage::OrderRecord o;
    o.id = oid;
    o.broker_order_id = broker_id;
    o.symbol = sym;
    o.action = core::Action::Buy;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = px(limit_p);
    o.notional_usd = money(notional);
    o.fee_usd = money(fee);
    o.status = core::OrderStatus::Filled;
    o.submitted_et_date = session_date;
    o.effective_et_date = session_date;
    o.created_at = ts_iso;
    o.updated_at = ts_iso;
    e.ledger->save_order(o);

    storage::OrderFill f;
    f.order_id = oid;
    f.symbol = sym;
    f.action = "BUY";
    f.delta_qty = Shares::of(qty);
    f.cum_filled_qty = Shares::of(qty);
    f.fill_price = px(fill_p);
    f.notional_usd = money(notional);
    f.fee_usd = money(fee);
    f.created_at = ts_iso;
    e.ledger->record_order_fill(f);
}

void add_sell_fill(m4a::Env& e, const std::string& oid, const std::string& sym, std::int64_t qty, const char* fill_p,
                   const char* notional, const char* fee, const std::string& session_date, const std::string& ts_iso) {
    storage::OrderRecord o;
    o.id = oid;
    o.broker_order_id = "BRK-" + oid;
    o.symbol = sym;
    o.action = core::Action::Sell;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = px(fill_p);
    o.notional_usd = money(notional);
    o.fee_usd = money(fee);
    o.status = core::OrderStatus::Filled;
    o.submitted_et_date = session_date;
    o.effective_et_date = session_date;
    o.created_at = ts_iso;
    o.updated_at = ts_iso;
    e.ledger->save_order(o);

    storage::OrderFill f;
    f.order_id = oid;
    f.symbol = sym;
    f.action = "SELL";
    f.delta_qty = Shares::of(qty);
    f.cum_filled_qty = Shares::of(qty);
    f.fill_price = px(fill_p);
    f.notional_usd = money(notional);
    f.fee_usd = money(fee);
    f.created_at = ts_iso;
    e.ledger->record_order_fill(f);
}

void set_manual_holding(m4a::Env& e, const std::string& sym, std::int64_t shares, const char* avg_cost) {
    storage::ManualPosition mp;
    mp.symbol = sym;
    mp.shares = Shares::of(shares);
    mp.avg_cost = px(avg_cost);
    e.ledger->save_manual_position(mp, e.ctx->now_iso());
}

void add_queued_buy_comp(m4a::Env& e, const std::string& id, const std::string& sym, std::int64_t qty,
                         const char* budget_cap) {
    storage::QueuedCompensationOrder c;
    c.id = id;
    c.source = storage::CompSource::Spot;
    c.symbol = sym;
    c.action = core::Action::Buy;
    c.leg_type = storage::LegType::Spot;
    c.quantity = Shares::of(qty);
    c.budget_cap_usd = money(budget_cap);
    c.status = core::CompStatus::Queued;
    c.created_at = e.ctx->now_iso();
    e.ledger->save_compensation_order(c, c.created_at);
}

struct CapturedLogs {
    std::shared_ptr<core::MemoryLogSink> sink = std::make_shared<core::MemoryLogSink>();
    CapturedLogs() { engine::set_engine_logger(std::make_shared<core::Logger>(sink, core::LogLevel::Debug)); }
    ~CapturedLogs() { engine::set_engine_logger(nullptr); }
    int count(std::string_view level_str, std::string_view event_needle) const {
        int n = 0;
        const std::string lv_tag = "\"level\":\"" + std::string(level_str) + "\"";
        const std::string ev_tag = "\"event\":\"" + std::string(event_needle) + "\"";
        for (const auto& s : sink->lines()) {
            if (s.find(lv_tag) != std::string::npos && s.find(ev_tag) != std::string::npos) ++n;
        }
        return n;
    }
};

}  // namespace

TEST_SUITE("settlement.fallback") {

TEST_CASE("parse_us_balance / parse_tw_balance distinguish outage/null from malformed payload") {
    const auto us_bal_ok = parse_j(R"({"status":"Fetched","currency":"USD","buying_power":"22931.13","balance":"27776.44"})");
    const auto out_rpc = broker::parse_us_balance(us_bal_ok, std::nullopt, "code: 502, detail: GTRA");
    REQUIRE(out_rpc.has_value());
    CHECK_FALSE(out_rpc->settlement_verified);
    CHECK_FALSE(out_rpc->settlement_payload_malformed);

    const auto out_null = broker::parse_us_balance(us_bal_ok, parse_j("null"), "");
    REQUIRE(out_null.has_value());
    CHECK_FALSE(out_null->settlement_verified);
    CHECK_FALSE(out_null->settlement_payload_malformed);

    const auto out_obj = broker::parse_us_balance(us_bal_ok, parse_j(R"({"unexpected":1})"), "");
    REQUIRE(out_obj.has_value());
    CHECK_FALSE(out_obj->settlement_verified);
    CHECK(out_obj->settlement_payload_malformed);

    const auto out_bad_row = broker::parse_us_balance(us_bal_ok, parse_j(R"([{"currency":"USD"}])"), "");
    REQUIRE(out_bad_row.has_value());
    CHECK_FALSE(out_bad_row->settlement_verified);
    CHECK(out_bad_row->settlement_payload_malformed);

    const auto out_no_ccy = broker::parse_us_balance(us_bal_ok, parse_j(R"([{"net_amount":"-100"}])"), "");
    REQUIRE(out_no_ccy.has_value());
    CHECK_FALSE(out_no_ccy->settlement_verified);
    CHECK(out_no_ccy->settlement_payload_malformed);

    const auto tw_bal_ok = parse_j(R"({"status":"Fetched","acc_balance":"35730","errmsg":""})");
    const auto tw_rpc = broker::parse_tw_balance(tw_bal_ok, std::nullopt, tpe("2026-12-12", 19, 0), "timeout");
    REQUIRE(tw_rpc.has_value());
    CHECK_FALSE(tw_rpc->settlement_verified);
    CHECK_FALSE(tw_rpc->settlement_payload_malformed);

    const auto tw_mal = broker::parse_tw_balance(tw_bal_ok, parse_j(R"([{"T":1}])"), tpe("2026-12-12", 19, 0), "");
    REQUIRE(tw_mal.has_value());
    CHECK_FALSE(tw_mal->settlement_verified);
    CHECK(tw_mal->settlement_payload_malformed);
}

TEST_CASE("US live Saturday 502 GTRA: exact VPS scenario auto-syncs 27776.44 -> 22937.67, unlocks buy gate, withdrawable & deficit ack") {
    CapturedLogs logs;
    // Saturday 2026-12-12 06:30 NY (19:30 Taipei)
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-12", 6, 30), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = true;
    e.settings.fee_rate_pct = ratio("0.08");
    e.settings.cash_reconcile_tolerance_usd = money("1.00");

    // Friday 2026-12-11 fill: 35 SPCX @ 138.1399 (limit 138.23 -> SinoPac 0.15% earmark = 4845.31, local booked = 4838.77)
    add_buy_fill(e, "ord-fri", "BRK-FRI", "SPCX", 35, "138.23", "138.1399", "4834.90", "3.87", "2026-12-11",
                 "2026-12-11T14:32:10Z");
    set_manual_holding(e, "SPCX", 74, "134.50");
    add_queued_buy_comp(e, "comp-spcx-all", "SPCX", 62, "8669.93");
    e.set_cash(money("27776.44"));

    e.mock->live_balance_check = true;
    e.mock->positions = std::vector<broker::BrokerPosition>{make_pos("SPCX", 74, "134.50")};
    e.mock->all_trades = {};
    e.mock->balance = make_us_outage_bal("22931.13", "27776.44");

    // 1) Reconcile activates ledger-compensated fallback, confirms via 2 probes, and aligns 27776.44 -> 22937.67
    const Json recon = engine::reconcile_positions(*e.ctx);
    CHECK(recon.value("status", "") == "matched");
    CHECK(recon["cash"].value("status", "") == "synced");
    CHECK(recon["cash"].value("settlement_fallback", false) == true);
    CHECK(recon["cash"].value("effective_broker_cash_usd", 0.0) == doctest::Approx(22937.67));
    CHECK(e.ctx->pools().broker_cash_usd == money("22937.67"));
    CHECK(e.ctx->balance().settlement_fallback_active);
    CHECK(e.ctx->balance().unverified.has_value());
    CHECK_FALSE(e.ctx->balance().verified.has_value());
    CHECK(e.mock->balance_calls >= 2);  // mandatory two-probe verification under fallback
    CHECK(logs.count("info", "settlement_fallback_active") >= 1);
    CHECK(logs.count("warn", "settlement_unverified") == 0);

    // 2) Safe withdrawable: min(22931.13 - 8669.93, 27776.44 - 4838.77 - 8669.93) = 14261.20
    const Json wd = engine::compute_safe_withdrawable(*e.ctx, true);
    CHECK(wd.value("broker_verified", false) == true);
    CHECK(wd.value("settlement_fallback", false) == true);
    CHECK(wd.value("safe_withdrawable_usd", 0.0) == doctest::Approx(14261.20));
    CHECK(wd.value("effective_broker_cash_usd", 0.0) == doctest::Approx(22937.67));

    // 3) Buy cash gate allows valid $1,000 buy and blocks $14,265 (strictly bounded by buying_power - queued_comps)
    const auto g_ok = engine::evaluate_buy_cash_gate(*e.ctx, money("1000.00"));
    CHECK(g_ok.allowed);
    CHECK(g_ok.effective_free == money("14261.20"));
    CHECK(g_ok.balance_source.find("ledger_fallback") != std::string::npos);

    const auto g_big = engine::evaluate_buy_cash_gate(*e.ctx, money("14265.00"));
    CHECK_FALSE(g_big.allowed);
    REQUIRE(g_big.block_code.has_value());
    CHECK(*g_big.block_code == engine::BlockCode::InsufficientCash);

    // 4) Real external -$500 bank withdrawal (both total & avail drop by $500 -> unexplained_hold stays $0): deficit ack works
    e.settings.auto_sync_broker_cash = false;
    e.mock->balance = make_us_outage_bal("22431.13", "27276.44");
    const Json ack = engine::acknowledge_cash_deficit(*e.ctx, "外部轉出 500 美元", true, "idem-fb-500");
    CHECK(ack.value("ok", false) == true);
    CHECK(ack.value("settlement_fallback", false) == true);
    CHECK(ack.value("new_broker_cash_usd", 0.0) == doctest::Approx(22437.67));
    CHECK(e.ctx->pools().broker_cash_usd == money("22437.67"));
    CHECK(e.ctx->balance().settlement_fallback_active);
}

TEST_CASE("US Monday pre-open (08:00 NY) handles t0_buy with no spread leak or after overnight debit") {
    // Monday 2026-12-14 08:00 NY (before 09:30 RTH open; Friday fill settles today 2026-12-14)
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-14", 8, 0), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = false;
    e.settings.fee_rate_pct = ratio("0.08");

    add_buy_fill(e, "ord-fri", "BRK-FRI", "SPCX", 35, "138.23", "138.1399", "4834.90", "3.87", "2026-12-11",
                 "2026-12-11T14:32:10Z");
    set_manual_holding(e, "SPCX", 35, "138.25");
    e.set_cash(money("22937.67"));

    e.mock->live_balance_check = true;
    e.mock->positions = std::vector<broker::BrokerPosition>{make_pos("SPCX", 35, "138.25")};
    e.mock->all_trades = {};

    // Case A1 (D01-P2-1): if broker still holds limit-price spread $3.15 past EOD without debiting, overnight T-1 headroom
    // grants ONLY 0.15% fee delta (no limit-fill spread), so $3.15 excess over booked+fee fails conservatively!
    e.mock->balance = make_us_outage_bal("22931.13", "27776.44");
    const Json r_spread_held = engine::reconcile_positions(*e.ctx);
    CHECK(r_spread_held["cash"].value("status", "") == "unverified");

    // Case A2: broker released overnight spread to exact fill cost + 0.15% fee (diff 4842.15) BEFORE debit -> net = 22937.67
    e.mock->balance = make_us_outage_bal("22934.29", "27776.44");
    const Json r_before = engine::reconcile_positions(*e.ctx);
    CHECK(r_before.value("status", "") == "matched");
    CHECK(r_before["cash"].value("effective_broker_cash_usd", 0.0) == doctest::Approx(22937.67));
    CHECK(r_before["cash"].value("adjusted_diff_usd", 999.0) == doctest::Approx(0.0));

    // Case B: SinoPac ALREADY debited total_cash overnight (22937.67 / 22937.67) -> net = 22937.67, diff = 0
    e.mock->balance = make_us_outage_bal("22937.67", "22937.67");
    const Json r_after = engine::reconcile_positions(*e.ctx);
    CHECK(r_after.value("status", "") == "matched");
    CHECK(r_after["cash"].value("effective_broker_cash_usd", 0.0) == doctest::Approx(22937.67));
    CHECK(r_after["cash"].value("adjusted_diff_usd", 999.0) == doctest::Approx(0.0));
}

TEST_CASE("P1-02: US unexplained hold or surplus (with and without same-day sell) strictly fails closed across gate, withdrawable & report") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-12", 10, 0), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = true;
    e.settings.fee_rate_pct = ratio("0.08");

    // Scenario A (no today sell): $30,000 local, raw_tot=30,000, raw_avail=20,000 (external $10,000 hold/loss)
    e.set_cash(money("30000.00"));
    e.mock->live_balance_check = true;
    e.mock->positions = std::vector<broker::BrokerPosition>{};
    e.mock->all_trades = {};
    e.mock->balance = make_us_outage_bal("20000.00", "30000.00");

    const Json r_a = engine::reconcile_positions(*e.ctx);
    CHECK(r_a["cash"].value("status", "") == "unverified");
    CHECK(r_a["cash"].value("auto_synced", true) == false);
    CHECK_FALSE(e.ctx->balance().settlement_fallback_active);
    CHECK(e.ctx->pools().broker_cash_usd == money("30000.00"));
    const auto g_a = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"));
    CHECK_FALSE(g_a.allowed);
    REQUIRE(g_a.block_code.has_value());
    CHECK(*g_a.block_code == engine::BlockCode::BalanceUnavailable);
    CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("broker_verified", true) == false);
    CHECK_THROWS_AS(engine::apply_broker_cash_sync(*e.ctx), engine::EngineError);
    CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "測試", false, "idem-hold-a"), engine::EngineError);

    // Scenario B (same-day $10k sell offsets $10k external hold): raw_tot=30k, raw_avail=30k, unposted_sell=10k
    // MUST STILL fail closed everywhere (must NOT allow overbuy using unsettled sell or report $30k withdrawable!)
    add_sell_fill(e, "ord-sell-b", "AAPL", 50, "200.00", "10000.00", "0.00", "2026-12-12", "2026-12-12T15:00:00Z");
    e.set_cash(money("40000.00"));
    e.mock->balance = make_us_outage_bal("30000.00", "30000.00");
    engine::invalidate_live_balance_cache(*e.ctx);

    const Json r_b = engine::reconcile_positions(*e.ctx);
    CHECK(r_b["cash"].value("status", "") == "unverified");
    const auto g_b = engine::evaluate_buy_cash_gate(*e.ctx, money("1000.00"));
    CHECK_FALSE(g_b.allowed);
    REQUIRE(g_b.block_code.has_value());
    CHECK(*g_b.block_code == engine::BlockCode::BalanceUnavailable);
    CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("broker_verified", true) == false);

    // Scenario B2 (benign $0 external hold + today $10k sell): fallback allowed AND sell_in_avail = $10k strictly deducted!
    e.mock->balance = make_us_outage_bal("40000.00", "30000.00");
    engine::invalidate_live_balance_cache(*e.ctx);
    const Json wd_clean = engine::compute_safe_withdrawable(*e.ctx, true);
    CHECK(wd_clean.value("broker_verified", false) == true);
    CHECK(wd_clean.value("settlement_fallback", false) == true);
    CHECK(wd_clean.value("safe_withdrawable_usd", -1.0) == doctest::Approx(30000.0));  // never $40,000!

    // Scenario C: external $1,000 unrecorded sell surplus into buying_power (avail 41,000 > tot 30,000 + sell 10,000)
    e.mock->balance = make_us_outage_bal("41000.00", "30000.00");
    engine::invalidate_live_balance_cache(*e.ctx);
    const Json r_c = engine::reconcile_positions(*e.ctx);
    CHECK(r_c["cash"].value("status", "") == "unverified");
    CHECK(e.ctx->pools().broker_cash_usd == money("40000.00"));
}

TEST_CASE("US pre-open t0_sell > 0 blocks fallback until RTH open") {
    // Monday 2026-12-14 08:00 NY: Friday sell settles today
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-14", 8, 0), false);
    e.settings.strict_live_balance_check = true;
    add_sell_fill(e, "ord-sell-fri", "AAPL", 10, "200.00", "2000.00", "1.60", "2026-12-11", "2026-12-11T15:00:00Z");
    e.set_cash(money("10000.00"));

    e.mock->live_balance_check = true;
    e.mock->positions = std::vector<broker::BrokerPosition>{};
    e.mock->all_trades = {};
    e.mock->balance = make_us_outage_bal("10000.00", "10000.00");

    const auto g_pre = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"));
    CHECK_FALSE(g_pre.allowed);
    REQUIRE(g_pre.block_code.has_value());
    CHECK(*g_pre.block_code == engine::BlockCode::BalanceUnavailable);
    CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("broker_verified", true) == false);

    // Advance past 09:30 NY RTH open -> fallback allowed
    e.clock.advance_ms(70'000);
    e.clock.set_utc_ms(ny("2026-12-14", 9, 35));
    const auto g_post = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"));
    CHECK(g_post.allowed);
}

TEST_CASE("Every pillar violation strictly blocks settlement fallback (fail-closed)") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-12", 10, 0), false);
    e.settings.strict_live_balance_check = true;
    set_manual_holding(e, "SPCX", 10, "130.00");
    e.set_cash(money("10000.00"));

    e.mock->live_balance_check = true;
    e.mock->balance = make_us_outage_bal("10000.00", "10000.00");
    const auto clean_pos = std::vector<broker::BrokerPosition>{make_pos("SPCX", 10, "130.00")};

    auto check_blocked = [&](const char* label) {
        INFO(label);
        const auto v = engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {true, true, std::nullopt, 0});
        CHECK_FALSE(v.allowed);
        CHECK_FALSE(v.reason.empty());
    };

    // Baseline passes
    e.mock->positions = clean_pos;
    e.mock->all_trades = {};
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {true, true, std::nullopt, 0}).allowed);

    // 1) Malformed non-empty settlement payload
    e.mock->balance = make_us_outage_bal("10000.00", "10000.00", true);
    check_blocked("malformed payload");
    e.mock->balance = make_us_outage_bal("10000.00", "10000.00", false);

    // 2) Missing total_cash on prefunded US account
    e.mock->balance->total_cash.reset();
    check_blocked("missing total_cash");
    e.mock->balance->total_cash = money("10000.00");

    // 3) list_positions() returns nullopt
    e.mock->positions.reset();
    check_blocked("positions nullopt");

    // 4) Integer position mismatch
    e.mock->positions = std::vector<broker::BrokerPosition>{make_pos("SPCX", 12, "130.00")};
    check_blocked("position mismatch");

    // 5) Fractional position remainder
    e.mock->positions = std::vector<broker::BrokerPosition>{make_pos("SPCX", 10, "130.00", ratio("0.25"))};
    check_blocked("fractional position remainder");
    e.mock->positions = clean_pos;

    // 6) list_all_trades() throws RPC error
    e.mock->list_trades_throws = true;
    check_blocked("list_all_trades throws");
    e.mock->list_trades_throws = false;

    // 7) Untracked external filled/working broker trade (while 0-fill Cancelled external trade is allowed)
    broker::BrokerTradeStatus ext_cancel;
    ext_cancel.broker_order_id = "EXT-CXL";
    ext_cancel.symbol = "NVDA";
    ext_cancel.status = broker::TradeStatus::Cancelled;
    ext_cancel.filled_qty = Shares::of(0);
    e.mock->all_trades = {ext_cancel};
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {true, true, std::nullopt, 0}).allowed);

    broker::BrokerTradeStatus ext_fill;
    ext_fill.broker_order_id = "EXT-FILL";
    ext_fill.symbol = "NVDA";
    ext_fill.status = broker::TradeStatus::Filled;
    ext_fill.filled_qty = Shares::of(5);
    e.mock->all_trades = {ext_fill};
    check_blocked("untracked external fill");

    // 8) Tracked order with unbooked fill_qty or fractional fill
    add_buy_fill(e, "ord-tr", "BRK-TR", "SPCX", 10, "130.00", "130.00", "1300.00", "1.04", "2026-12-01",
                 "2026-12-01T15:00:00Z");
    broker::BrokerTradeStatus unbooked;
    unbooked.broker_order_id = "BRK-TR";
    unbooked.symbol = "SPCX";
    unbooked.status = broker::TradeStatus::Filled;
    unbooked.filled_qty = Shares::of(12);  // > local 10
    e.mock->all_trades = {unbooked};
    check_blocked("unbooked fill qty");

    unbooked.filled_qty = Shares::of(10);
    unbooked.has_fractional_fill = true;
    e.mock->all_trades = {unbooked};
    check_blocked("fractional trade fill");
    e.mock->all_trades = {};

    // 9) NeedsReview order in SQLite
    storage::OrderRecord rev;
    rev.id = "ord-rev";
    rev.symbol = "SPCX";
    rev.action = core::Action::Buy;
    rev.quantity = Shares::of(1);
    rev.status = core::OrderStatus::NeedsReview;
    rev.created_at = e.ctx->now_iso();
    rev.updated_at = rev.created_at;
    e.ledger->save_order(rev);
    check_blocked("needs_review order");
    rev.status = core::OrderStatus::Cancelled;
    e.ledger->save_order(rev);

    // 10) Negative cache expires after 10s, then positive cache reuses within 60s and refreshes on session_gen bump
    CHECK_FALSE(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {}).allowed);  // negative cache active
    e.clock.advance_ms(11'000);
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {}).allowed);
    const auto p_calls_1 = e.mock->list_positions_calls;
    const auto t_calls_1 = e.mock->list_trades_calls;
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {}).allowed);
    CHECK(e.mock->list_positions_calls == p_calls_1);
    CHECK(e.mock->list_trades_calls == t_calls_1);

    e.mock->session_gen += 1;
    CHECK(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {}).allowed);
    CHECK(e.mock->list_positions_calls == p_calls_1 + 1);
    CHECK(e.mock->list_trades_calls == t_calls_1 + 1);
}

TEST_CASE("P1-01: TW post-settlement account is strictly FORBIDDEN from fallback and auto-recovers when settlements recovers") {
    // 2026-12-12 Saturday 14:00 Taipei
    m4a::Env tw(BrokerType::ShioajiTwLive, tpe("2026-12-12", 14, 0), false);
    tw.settings.strict_live_balance_check = true;
    tw.settings.auto_sync_broker_cash = true;
    tw.settings.tw_fee_discount = ratio("0.28");
    tw.settings.reconcile_interval_minutes = 10;

    set_manual_holding(tw, "2330", 1000, "1000");
    tw.set_cash(money("500000"));

    tw.mock->live_balance_check = true;
    tw.mock->positions = std::vector<broker::BrokerPosition>{make_pos("2330", 1000, "1000")};
    tw.mock->all_trades = {};
    // Non-prefunded TW balance without settlements() MUST stay strictly fail-closed!
    tw.mock->balance = make_tw_outage_bal("1500000");

    CHECK_FALSE(engine::evaluate_settlement_fallback(*tw.ctx, *tw.mock->balance, {true, true, std::nullopt, 0}).allowed);
    const auto g_block = engine::evaluate_buy_cash_gate(*tw.ctx, money("10000"));
    CHECK_FALSE(g_block.allowed);
    REQUIRE(g_block.block_code.has_value());
    CHECK(*g_block.block_code == engine::BlockCode::BalanceUnavailable);

    const Json wd_block = engine::compute_safe_withdrawable(*tw.ctx, true);
    CHECK(wd_block.value("broker_verified", true) == false);

    engine::OrderGateway gw(*tw.ctx);
    engine::MonitorOptions opt;
    opt.broker_health = false;
    opt.subscriptions = false;
    (void)engine::run_account_cycle(*tw.ctx, *tw.gw, opt);
    CHECK_FALSE(tw.ctx->balance().settlement_fallback_active);
    CHECK(tw.ctx->last_cash_report().status == "unverified");
    CHECK(tw.ctx->pools().broker_cash_usd == money("500000"));
    CHECK_THROWS_AS(engine::apply_broker_cash_sync(*tw.ctx), engine::EngineError);

    // Rule 6 active recovery: once TW settlements() recovers (within 31s), buy gate & withdrawable unlock automatically
    tw.clock.advance_ms(31'000);
    broker::BrokerAccountBalance tw_ok;
    tw_ok.currency = "TWD";
    tw_ok.available_cash = money("500000");
    tw_ok.total_cash = money("500000");
    tw_ok.buy_settlements_prefunded = false;
    tw_ok.settlement_verified = true;
    tw.mock->balance = tw_ok;

    (void)engine::run_account_cycle(*tw.ctx, gw, opt);
    CHECK(tw.ctx->last_cash_report().status == "matched");
    CHECK(tw.saw("settlement_verified_recovered"));
    CHECK(engine::evaluate_buy_cash_gate(*tw.ctx, money("10000")).allowed);
    CHECK(engine::compute_safe_withdrawable(*tw.ctx, true).value("broker_verified", false) == true);
}

TEST_CASE("Rule 6 active recovery: monitor keeps 30s re-probe during fallback and emits settlement_verified_recovered on broker recovery") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-12", 10, 0), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = false;
    e.settings.reconcile_interval_minutes = 10;
    e.set_cash(money("10000.00"));

    e.mock->live_balance_check = true;
    e.mock->positions = std::vector<broker::BrokerPosition>{};
    e.mock->all_trades = {};
    e.mock->balance = make_us_outage_bal("10000.00", "10000.00");

    engine::MonitorOptions opt;
    opt.broker_health = false;
    opt.subscriptions = false;

    // Cycle 1: enters fallback (matched via fallback, NOT officially recovered)
    (void)engine::run_account_cycle(*e.ctx, *e.gw, opt);
    CHECK(e.ctx->balance().settlement_fallback_active);
    CHECK(e.ctx->last_cash_report().status == "matched");
    CHECK(e.ctx->last_cash_report().json.value("settlement_fallback", false) == true);
    CHECK_FALSE(e.saw("settlement_verified_recovered"));
    const auto calls_after_c1 = e.mock->balance_calls;

    // Advance 31s (< 10 min normal interval, > 30s Rule 6 re-probe interval) while settlements() is now healthy!
    e.clock.advance_ms(31'000);
    broker::BrokerAccountBalance healthy_bal;
    healthy_bal.currency = "USD";
    healthy_bal.available_cash = money("10000.00");
    healthy_bal.total_cash = money("10000.00");
    healthy_bal.buy_settlements_prefunded = true;
    healthy_bal.settlement_verified = true;
    e.mock->balance = healthy_bal;

    (void)engine::run_account_cycle(*e.ctx, *e.gw, opt);
    CHECK(e.mock->balance_calls > calls_after_c1);
    CHECK_FALSE(e.ctx->balance().settlement_fallback_active);
    CHECK_FALSE(e.ctx->balance().unverified.has_value());
    CHECK(e.ctx->balance().verified.has_value());
    CHECK(e.saw("settlement_verified_recovered"));
}

TEST_CASE("P1-03: post_snap Submitted orders excluded from broker_open so consecutive US buys keep effective_payable & CashMismatch intact") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 9, 33), false);
    e.mock->live_balance_check = true;
    e.settings.fee_rate_pct = core::Ratio::from_raw(8'000'000);
    e.settings.strict_live_balance_check = true;
    e.set_cash(money("22937.67"));

    // Friday intraday filled buy: 35 SPCX LMT 138.23 filled at 138.1399 ($4,838.77 booked)
    add_buy_fill(e, "ord-dec11-p103", "BRK-DEC11-P103", "SPCX", 35, "138.23", "138.1399", "4834.90", "3.87",
                 "2026-12-11", "2026-12-11T14:32:10Z");

    // 9 existing Submitted DAY buys already reflected in broker buying_power
    const std::pair<int, const char*> open_buys[] = {
        {10, "126.00"}, {10, "124.00"}, {10, "122.00"}, {10, "120.00"}, {7, "113.00"},
        {24, "123.00"}, {7, "131.95"},  {7, "123.11"},  {7, "114.87"},
    };
    int idx = 0;
    for (const auto& [q, p] : open_buys) {
        storage::OrderRecord o;
        o.id = "ord-p103-open-" + std::to_string(++idx);
        o.broker_order_id = "BRK-" + o.id;
        o.symbol = "SPCX";
        o.action = core::Action::Buy;
        o.order_type = storage::OrderKind::Lmt;
        o.tif = storage::TifType::Day;
        o.quantity = Shares::of(q);
        o.limit_price = px(p);
        o.status = core::OrderStatus::Submitted;
        o.created_at = "2026-12-11T14:32:08Z";
        o.updated_at = o.created_at;
        e.ledger->save_order(o);
    }

    // 10th Submitted order ($5,000) placed right after snapshot -> tracked in post_snap (NOT yet deducted in raw_avail)
    storage::OrderRecord ord10;
    ord10.id = "ord-p103-10th";
    ord10.broker_order_id = "BRK-P103-10";
    ord10.symbol = "SPCX";
    ord10.action = core::Action::Buy;
    ord10.order_type = storage::OrderKind::Lmt;
    ord10.tif = storage::TifType::Day;
    ord10.quantity = Shares::of(50);
    ord10.limit_price = px("100.00");
    ord10.status = core::OrderStatus::Submitted;
    ord10.created_at = "2026-12-11T14:33:00Z";
    ord10.updated_at = ord10.created_at;
    e.ledger->save_order(ord10);

    broker::BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.total_cash = money("27776.44");
    bal.available_cash = money("11661.73");
    bal.settlement_verified = true;
    bal.buy_settlements_prefunded = true;
    e.mock->balance = bal;
    engine::seed_live_balance_cache(*e.ctx, bal, std::nullopt, false);
    e.ctx->balance().post_snap.emplace_back(
        ord10.id, engine::PostSnapBuy{money("5000.00"), money("5004.00"), Shares::of(50), e.ctx->mono_ms(),
                                      money("11661.73"), false});

    const auto res10 = engine::buy_reservations(*e.ctx, e.settings, {}, true);
    CHECK(res10.broker_open < money("12000.00"));  // ord10 excluded from broker_open!
    CHECK(res10.unconfirmed >= money("5000.00"));  // ord10 stays in unconfirmed!

    const auto wd10 = engine::compute_safe_withdrawable(*e.ctx, false);
    CHECK(wd10["pending_payable_usd"].get<double>() == doctest::Approx(4838.77));
    CHECK(wd10["effective_broker_cash_usd"].get<double>() == doctest::Approx(22937.67));
    // settled free = min(avail 11661.73 - 5004, tot 22937.67 - 16265.51) = 6657.73 (NO +4,838.77 inflation!)
    CHECK(wd10["safe_withdrawable_usd"].get<double>() == doctest::Approx(6657.73));
    CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("6700.00")).allowed);
    // D01-P1-01: Advance past 30s balance TTL + real external -$4,000 withdrawal while raw_avail dropped < $5,000:
    // prefunded !closed_pending_drop ord10 MUST remain in post_snap and MUST still detect -$4,000 CashMismatch!
    e.clock.advance_ms(35'000);
    bal.total_cash = money("23776.44");
    bal.available_cash = money("7661.73");
    e.mock->balance = bal;
    engine::CashGateOptions fresh_opt;
    fresh_opt.force_refresh_broker = true;
    const auto gate_def = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"), fresh_opt);
    CHECK_FALSE(gate_def.allowed);
    REQUIRE(gate_def.block_code.has_value());
    CHECK(*gate_def.block_code == engine::BlockCode::CashMismatch);
}

TEST_CASE("D01-P2-1 & D01-P2-2: wide limit spread release does not mint cash in auto-sync; unparseable US buy fill is conserved") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-12", 10, 0), false);
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = true;
    e.settings.fee_rate_pct = ratio("0.08");
    e.settings.cash_reconcile_tolerance_usd = money("1.00");

    // Wide limit $110 vs fill $100 (100 shares -> booked = $10,008.00, 0.15% on fill = $10,015.00; released $1k spread)
    add_buy_fill(e, "ord-wide", "BRK-WIDE", "NVDA", 100, "110.00", "100.00", "10000.00", "8.00", "2026-12-11",
                 "2026-12-11T15:00:00Z");
    e.set_cash(money("20000.00"));

    // Broker released limit spread ($1,000), now holding only fill * 1.0015 ($10,015.00):
    // raw_tot = 30,008, raw_avail = 19,993 -> true settled cash is STILL exact $20,000.00!
    broker::BrokerAccountBalance bal;
    bal.currency = "USD";
    bal.total_cash = money("30008.00");
    bal.available_cash = money("19993.00");
    bal.settlement_verified = true;
    bal.buy_settlements_prefunded = true;
    e.mock->live_balance_check = true;
    e.mock->balance = bal;
    e.mock->positions = std::vector<broker::BrokerPosition>{make_pos("NVDA", 100, "100.00")};

    const Json recon = engine::reconcile_positions(*e.ctx);
    CHECK(recon["cash"].value("auto_synced", true) == false);
    CHECK(e.ctx->pools().broker_cash_usd == money("20000.00"));  // ZERO fake spread cash!

    // D01-P2-2: unparseable BUY fill date is conservatively included in future_buy (and blocks fallback)
    add_buy_fill(e, "ord-badts", "BRK-BADTS", "AAPL", 1, "100.00", "100.00", "100.00", "0.08", "not-a-date",
                 "corrupt-ts");
    const auto us_b = engine::us_buy_settlement(*e.ctx, bal);
    CHECK(us_b.future_buy >= money("10108.08"));
    bal.settlement_verified = false;
    bal.settlement_error = "code: 502";
    CHECK_FALSE(engine::evaluate_settlement_fallback(*e.ctx, bal, {true, true, std::nullopt, 0}).allowed);
}

TEST_CASE("Bank maintenance 0.00/0.00 blocks fallback, preserves ledger, and Rule 6 auto-recovers when bank resumes") {
    m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-12", 13, 8), false);  // Sunday 02:08 CST == Sat 13:08 ET
    e.settings.strict_live_balance_check = true;
    e.settings.auto_sync_broker_cash = true;
    e.settings.fee_rate_pct = ratio("0.08");
    add_buy_fill(e, "ord-fri", "BRK-FRI", "SPCX", 35, "138.23", "138.1399", "4834.90", "3.87", "2026-12-11", "2026-12-11T14:32:10Z");
    set_manual_holding(e, "SPCX", 74, "134.50");
    e.set_cash(money("22937.67"));
    e.mock->live_balance_check = true;
    e.mock->positions = std::vector<broker::BrokerPosition>{make_pos("SPCX", 74, "134.50")};

    // Phase 1: SinoPac Sunday maintenance (502 GTRA + balance 0.00/0.00) must NOT enter fallback or report -$22,937.67 mismatch.
    e.mock->balance = make_us_outage_bal("0.00", "0.00");
    CHECK_FALSE(engine::evaluate_settlement_fallback(*e.ctx, *e.mock->balance, {true, true, std::nullopt, 0}).allowed);
    const Json r1 = engine::reconcile_positions(*e.ctx);
    CHECK(r1.value("status", "") == "unverified");
    CHECK(r1["cash"].value("status", "") == "unverified");
    CHECK(r1["cash"].value("settlement_fallback", false) == false);
    CHECK(e.ctx->pools().broker_cash_usd == money("22937.67"));
    const auto g1 = engine::evaluate_buy_cash_gate(*e.ctx, money("100.00"));
    CHECK_FALSE(g1.allowed);
    CHECK(g1.block_code == engine::BlockCode::BalanceUnavailable);
    CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("broker_verified", true) == false);
    CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "維護測試", false, "idem-m-01"), engine::EngineError);
    CHECK_THROWS_AS(engine::apply_broker_cash_sync(*e.ctx), engine::EngineError);
    // Phase 2: Securities settlements() recovers returning -$4,838.77 while bank gateway still reports 0.00/0.00.
    e.clock.advance_ms(15'000);
    broker::BrokerAccountBalance bal_v0;
    bal_v0.currency = "USD";
    bal_v0.available_cash = money("0.00");
    bal_v0.total_cash = money("0.00");
    bal_v0.pending_settlement = money("-4838.77");
    bal_v0.pending_payable = money("4838.77");
    bal_v0.settlement_verified = true;
    bal_v0.buy_settlements_prefunded = true;
    bal_v0.settlement_rows = {broker::BrokerSettlement{"2026-12-14", money("-4838.77"), std::nullopt, "USD"}};
    e.mock->balance = bal_v0;
    const Json r2 = engine::reconcile_positions(*e.ctx);
    CHECK(r2.value("status", "") == "unverified");
    CHECK(r2["cash"].value("status", "") == "unverified");
    CHECK_FALSE(engine::evaluate_buy_cash_gate(*e.ctx, money("100.00")).allowed);
    CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("broker_verified", true) == false);
    CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "維護測試2", false, "idem-m-02"), engine::EngineError);
    // Phase 3 (Rule 6 Auto-Recovery): Bank maintenance finishes returning 22931.13 / 27776.44 -> auto-recovers.
    e.clock.advance_ms(35'000);
    bal_v0.available_cash = money("22931.13");
    bal_v0.total_cash = money("27776.44");
    e.mock->balance = bal_v0;
    const Json r3 = engine::reconcile_positions(*e.ctx);
    CHECK(r3.value("status", "") == "matched");
    CHECK(r3["cash"].value("status", "") == "matched");
    CHECK(r3["cash"].value("effective_broker_cash_usd", 0.0) == doctest::Approx(22937.67));
    CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100.00")).allowed);
    CHECK(engine::compute_safe_withdrawable(*e.ctx, true).value("broker_verified", false) == true);
    // Control: Genuine 100% cash withdrawal with verified empty settlements (payable == 0) STILL detects CashMismatch.
    e.clock.advance_ms(35'000);
    bal_v0.pending_settlement = money("0.00");
    bal_v0.pending_payable = money("0.00");
    bal_v0.settlement_rows.clear();
    bal_v0.available_cash = money("0.00");
    bal_v0.total_cash = money("0.00");
    e.mock->balance = bal_v0;
    const Json r4 = engine::reconcile_positions(*e.ctx);
    CHECK(r4["cash"].value("status", "") == "mismatch");
    CHECK(r4["cash"].value("adjusted_diff_usd", 0.0) == doctest::Approx(-22937.67));
}

}  // namespace
