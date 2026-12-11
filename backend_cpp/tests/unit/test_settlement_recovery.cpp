// Settlement verification diagnostics, transient retry, and active recovery tests (Rule 6: No Degrade & Abandon).
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "core/log.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/monitor.hpp"
#include "engine/reconcile.hpp"
#include "m3_env.hpp"
#include "m4a_support.hpp"

#include <doctest/doctest.h>

#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace gt;
using core::BrokerType;
using m4a::money;
using m4a::ny;
using m4a::px;
using m4a::tpe;

broker::FeedJson parse_j(std::string_view s) { return feeds::parse_feed_json(s); }

// Thin test harness subclass exposing ShioajiBrokerBase::fetch_settlements over the sim fake_sidecar
// without weakening the production live-tier firewall or simulation balance guard.
class SettlementProbeUSBroker final : public broker::ShioajiBrokerBase {
public:
    SettlementProbeUSBroker(broker::ShioajiDeps deps, broker::ShioajiCredentials creds)
        : broker::ShioajiBrokerBase(std::move(deps), std::move(creds), core::Market::US) {}

    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return core::BrokerType::ShioajiSim; }
    broker::BrokerConnectionStatus get_status() override {
        broker::BrokerConnectionStatus st;
        fill_status_common(st);
        return st;
    }
    feeds::Quote get_quote(const std::string&) override { return {}; }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest&) override { return {}; }

    struct ProbeOut {
        std::optional<broker::BrokerAccountBalance> balance;
        bool retried{false};
        std::string raw_rpc_err;
    };

    ProbeOut probe_balance(int remaining_budget_ms = kBalanceTotalBudgetMs) {
        broker::FeedJson p = session_params();
        p["account"] = "us";
        const std::int64_t t0 = deps_.clock.now_mono_ms();
        broker::FeedJson bp = p;
        bp["timeout_ms"] = kBalanceSdkTimeoutMs;
        auto bal = rpc("account.balance", std::move(bp), kBalanceRpcTimeoutMs);
        if (!bal) return {};
        const int rem = static_cast<int>(std::max<std::int64_t>(0, remaining_budget_ms - (deps_.clock.now_mono_ms() - t0)));
        const SettlementFetch sf = fetch_settlements(p, rem);
        auto out = broker::parse_us_balance(broker::field(*bal, "balance"), sf.settlements, sf.error_detail);
        if (out && !out->settlement_error.empty()) out->settlement_error = scrub_error(out->settlement_error);
        return {std::move(out), sf.retried, sf.error_detail};
    }

protected:
    [[nodiscard]] std::string account_kind() const override { return "us"; }
    [[nodiscard]] std::string label() const override { return "永豐"; }
    void on_connected(const broker::FeedJson& r) override {
        broker_account_id_ = broker::wire_str(broker::field(broker::field(r, "us_account"), "account_id"));
        account_id_ = "H-****0000";
    }
    std::optional<broker::BrokerTradeStatus> parse_trade(const broker::FeedJson&) override { return std::nullopt; }
};

class QueuedBalanceBroker final : public broker::IBroker {
public:
    explicit QueuedBalanceBroker(core::BrokerType t) : inner_(t) { inner_.live_balance_check = true; }
    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return inner_.broker_type(); }
    broker::BrokerConnectionStatus connect() override { return inner_.connect(); }
    void disconnect() override { inner_.disconnect(); }
    broker::BrokerConnectionStatus get_status() override { return inner_.get_status(); }
    bool is_healthy() override { return inner_.is_healthy(); }
    bool session_connected_for_recovery() override { return inner_.session_connected_for_recovery(); }
    [[nodiscard]] bool supports_live_balance_check() const override { return true; }
    feeds::Quote get_quote(const std::string& s) override { return inner_.get_quote(s); }
    feeds::KbarsResult get_kbars_with_source(const std::string& s, int d, bool a, bool b, const std::string& c) override {
        return inner_.get_kbars_with_source(s, d, a, b, c);
    }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest& r) override { return inner_.place_order(r); }
    std::pair<bool, std::string> cancel_order(const std::string& id) override { return inner_.cancel_order(id); }
    std::optional<broker::BrokerTradeStatus> get_order_status(const std::string& id) override {
        return inner_.get_order_status(id);
    }
    std::map<std::string, broker::BrokerTradeStatus> sync_open_orders(const std::vector<std::string>& ids, bool t) override {
        return inner_.sync_open_orders(ids, t);
    }
    std::vector<broker::BrokerTradeStatus> list_all_trades() override { return inner_.list_all_trades(); }
    std::optional<std::vector<broker::BrokerPosition>> list_positions() override { return inner_.list_positions(); }
    std::optional<broker::BrokerAccountBalance> get_account_balance() override {
        ++balance_calls;
        if (!queue.empty()) {
            auto v = std::move(queue.front());
            queue.pop_front();
            return v;
        }
        return inner_.balance;
    }

    m4a::MockBroker inner_;
    std::deque<std::optional<broker::BrokerAccountBalance>> queue;
    std::int64_t balance_calls{0};
};

}  // namespace

TEST_SUITE("settlement.recovery") {
    TEST_CASE("parse_us_balance and parse_tw_balance populate scrubbed diagnostic settlement_error") {
        const auto us_bal = parse_j(R"({"currency":"USD","status":"Fetched","buying_power":"1000","balance":"1200"})");
        const auto tw_bal = parse_j(R"({"acc_balance":"50000","status":"Fetched"})");
        const std::int64_t morning = tpe("2026-12-11", 9, 0);

        // 1) RPC error propagated verbatim (no silent drop)
        const auto u_rpc = broker::parse_us_balance(us_bal, std::nullopt, "SystemMaintenance: 系統維護中");
        REQUIRE(u_rpc.has_value());
        CHECK_FALSE(u_rpc->settlement_verified);
        CHECK(u_rpc->settlement_error == "SystemMaintenance: 系統維護中");

        const auto t_rpc = broker::parse_tw_balance(tw_bal, std::nullopt, morning, "查詢逾時");
        REQUIRE(t_rpc.has_value());
        CHECK_FALSE(t_rpc->settlement_verified);
        CHECK(t_rpc->settlement_error == "查詢逾時");

        // 2) JSON null payload (SDK returned None)
        const auto u_null = broker::parse_us_balance(us_bal, broker::FeedJson());
        REQUIRE(u_null.has_value());
        CHECK_FALSE(u_null->settlement_verified);
        CHECK(u_null->settlement_error.find("null") != std::string::npos);

        const auto t_null = broker::parse_tw_balance(tw_bal, broker::FeedJson(), morning);
        REQUIRE(t_null.has_value());
        CHECK_FALSE(t_null->settlement_verified);
        CHECK(t_null->settlement_error.find("null") != std::string::npos);

        // 3) Malformed row: missing amount logs ONLY key names (never values)
        const auto bad_amt = parse_j(R"([{"trade_date":"2026-12-10","secret_val":"DO_NOT_LEAK","currency":"USD"}])");
        const auto u_bad = broker::parse_us_balance(us_bal, bad_amt);
        REQUIRE(u_bad.has_value());
        CHECK_FALSE(u_bad->settlement_verified);
        CHECK(u_bad->settlement_error.find("金額欄位") != std::string::npos);
        CHECK(u_bad->settlement_error.find("keys=[") != std::string::npos);
        CHECK(u_bad->settlement_error.find("DO_NOT_LEAK") == std::string::npos);

        // 4) Malformed US row: non-zero amount with missing currency logs key names only
        const auto no_ccy = parse_j(R"([{"settlement_date":"2026-12-11","net_amount":"-1376.10"}])");
        const auto u_noccy = broker::parse_us_balance(us_bal, no_ccy);
        REQUIRE(u_noccy.has_value());
        CHECK_FALSE(u_noccy->settlement_verified);
        CHECK(u_noccy->settlement_error.find("幣別欄位") != std::string::npos);
        CHECK(u_noccy->settlement_error.find("-1376.10") == std::string::npos);

        // 5) Valid Shioaji 1.8.0 IntlSettlement row with negative net_amount clears settlement_error
        const auto ok_rows = parse_j(
            R"([{"account_type":"H","trade_date":"2026-12-10","settlement_date":"2026-12-11","net_amount":"-1376.1","currency":"USD"}])");
        const auto u_ok = broker::parse_us_balance(us_bal, ok_rows);
        REQUIRE(u_ok.has_value());
        CHECK(u_ok->settlement_verified);
        CHECK(u_ok->settlement_error.empty());
        CHECK(u_ok->pending_payable == money("1376.10"));
    }

    TEST_CASE("fetch_settlements retries once on fast transient error/null and skips retry on SystemMaintenance") {
        core::SystemClock sys;
        m3test::MockHttp http;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        broker::SessionPool pool;
        auto sup = std::make_shared<broker::SidecarSupervisor>(m3test::sim_supervisor(5'000), sys);
        REQUIRE(sup->start().has_value());
        feeds::MarketDataProvider md(feeds::MdpOptions{core::Market::US, 60'000, true, false}, http, sys, cal);
        broker::ShioajiCredentials creds{"KEY-SETTLE-1", "SEC-SETTLE-1", "", "", "", true};
        SettlementProbeUSBroker us({sup, md, board, sys, cal, pool}, creds);
        REQUIRE(us.connect().connected);

        const auto cfg = [&](broker::FeedJson body) {
            auto r = sup->call("fake.configure", std::move(body));
            REQUIRE(r.has_value());
            return *r;
        };
        const auto calls_count = [&]() {
            auto r = sup->call("fake.configure", broker::FeedJson::object());
            REQUIRE(r.has_value());
            return (*r)["config"]["settlements_calls"].get<int>();
        };

        // 1) Transient 1-shot timeout -> inline retry succeeds transparently
        cfg({{"settlements_failures", broker::FeedJson::array({"timeout"})}, {"reset_settlements_calls", true}});
        const auto r1 = us.probe_balance();
        REQUIRE(r1.balance.has_value());
        CHECK(r1.retried);
        CHECK(r1.balance->settlement_verified);
        CHECK(r1.balance->settlement_error.empty());
        CHECK(r1.balance->pending_payable == money("120.50"));
        CHECK(calls_count() == 2);

        // 2) Transient 1-shot null -> inline retry succeeds transparently
        cfg({{"settlements_failures", broker::FeedJson::array({"none"})}, {"reset_settlements_calls", true}});
        const auto r2 = us.probe_balance();
        REQUIRE(r2.balance.has_value());
        CHECK(r2.retried);
        CHECK(r2.balance->settlement_verified);
        CHECK(calls_count() == 2);

        // 3) SystemMaintenance -> NEVER wastes an inline retry; exact reason surfaced
        cfg({{"settlements_failures", broker::FeedJson::array({"maintenance"})}, {"reset_settlements_calls", true}});
        const auto r3 = us.probe_balance();
        REQUIRE(r3.balance.has_value());
        CHECK_FALSE(r3.retried);
        CHECK_FALSE(r3.balance->settlement_verified);
        CHECK(r3.balance->settlement_error.find("SystemMaintenance") != std::string::npos);
        CHECK(calls_count() == 1);

        // 4) Persistent null -> retries once then reports null diagnostic
        cfg({{"settlements_failures", broker::FeedJson::array({"none", "none"})}, {"reset_settlements_calls", true}});
        const auto r4 = us.probe_balance();
        REQUIRE(r4.balance.has_value());
        CHECK(r4.retried);
        CHECK_FALSE(r4.balance->settlement_verified);
        CHECK(r4.balance->settlement_error.find("null") != std::string::npos);
        CHECK(calls_count() == 2);

        // 5) Malformed row -> no retry, exact missing-field key summary
        cfg({{"settlements_failures", broker::FeedJson::array({"bad_row"})}, {"reset_settlements_calls", true}});
        const auto r5 = us.probe_balance();
        REQUIRE(r5.balance.has_value());
        CHECK_FALSE(r5.retried);
        CHECK_FALSE(r5.balance->settlement_verified);
        CHECK(r5.balance->settlement_error.find("金額欄位") != std::string::npos);
        CHECK(r5.balance->settlement_error.find("trade_date") != std::string::npos);
        CHECK(calls_count() == 1);

        // 6) P2-1: SDK_TIMEOUT (-32005) WITHOUT data.retryable still retries inline and recovers
        cfg({{"settlements_failures", broker::FeedJson::array({"sdk_timeout_no_flag"})}, {"reset_settlements_calls", true}});
        const auto r6 = us.probe_balance();
        REQUIRE(r6.balance.has_value());
        CHECK(r6.retried);
        CHECK(r6.balance->settlement_verified);
        CHECK(calls_count() == 2);

        // 7) P3-3: HTTP 429 rate limit defers to monitor re-probe (no 0ms inline retry storm)
        cfg({{"settlements_failures", broker::FeedJson::array({"http_429"})}, {"reset_settlements_calls", true}});
        const auto r7 = us.probe_balance();
        REQUIRE(r7.balance.has_value());
        CHECK_FALSE(r7.retried);
        CHECK_FALSE(r7.balance->settlement_verified);
        CHECK(r7.balance->settlement_error.find("429") != std::string::npos);
        CHECK(calls_count() == 1);

        // 8) P1-2: Tight remaining shared budget (< 4s left after attempt 1) skips attempt 2 so total stays < 13s
        cfg({{"settlements_failures", broker::FeedJson::array({"timeout"})}, {"reset_settlements_calls", true}});
        const auto r8 = us.probe_balance(/*remaining_budget_ms=*/3'600);
        REQUIRE(r8.balance.has_value());
        CHECK_FALSE(r8.retried);
        CHECK_FALSE(r8.balance->settlement_verified);
        CHECK(calls_count() == 1);

        sup->stop();
    }

    TEST_CASE("unverified settlement surfaces exact reason, logs structured events, and fast-recovers in 30s") {
        auto sink = std::make_shared<core::MemoryLogSink>();
        engine::set_engine_logger(std::make_shared<core::Logger>(sink, core::LogLevel::Debug));
        struct LoggerReset {
            ~LoggerReset() { engine::set_engine_logger(nullptr); }
        } reset_logger;

        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 10, 0), false);
        e.mock->live_balance_check = true;
        e.set_cash(money("5000"));
        e.settings.reconcile_interval_minutes = 10;  // 10 min normal interval -> unverified must accelerate to 30 s!

        broker::BrokerAccountBalance unv;
        unv.currency = "USD";
        unv.available_cash = money("5000");
        unv.total_cash = money("5000");
        unv.buy_settlements_prefunded = true;
        unv.settlement_verified = false;
        unv.settlement_error = "SystemMaintenance: 例行系統維護中";
        e.mock->balance = unv;

        // 1) Safe withdrawable + cash gate surface the exact broker reason
        const auto w1 = engine::compute_safe_withdrawable(*e.ctx, true);
        CHECK_FALSE(w1["broker_verified"].get<bool>());
        CHECK(w1["note"].get<std::string>().find("SystemMaintenance: 例行系統維護中") != std::string::npos);

        engine::CashGateOptions gopt;
        gopt.read_only = true;
        const auto g1 = engine::evaluate_buy_cash_gate(*e.ctx, money("100"), gopt);
        CHECK_FALSE(g1.allowed);
        CHECK(g1.block_code == engine::BlockCode::BalanceUnavailable);
        CHECK(g1.reason.find("SystemMaintenance: 例行系統維護中") != std::string::npos);

        // 2) Monitor cycle records unverified cash report and logs structured warning (rate-limited within 60 s)
        engine::MonitorOptions mopt;
        mopt.subscriptions = false;
        mopt.broker_health = false;
        (void)engine::run_account_cycle(*e.ctx, *e.gw, mopt);
        CHECK(e.ctx->last_cash_report().status == "unverified");
        CHECK(e.ctx->last_cash_report().json["message"].get<std::string>().find("SystemMaintenance: 例行系統維護中") !=
              std::string::npos);

        const auto count_log = [&](std::string_view event_name) {
            int n = 0;
            for (const auto& ln : sink->lines()) {
                if (ln.find(event_name) != std::string::npos) ++n;
            }
            return n;
        };
        CHECK(count_log("\"event\":\"settlement_unverified\"") == 1);

        // 3) Broker recovers -> after just 31 s (well short of the 10-minute normal interval!), monitor re-probes and auto-clears!
        broker::BrokerAccountBalance ok = unv;
        ok.settlement_verified = true;
        ok.settlement_error.clear();
        e.mock->balance = ok;

        e.clock.advance_ms(31'000);
        e.events.clear();
        (void)engine::run_account_cycle(*e.ctx, *e.gw, mopt);
        CHECK(e.ctx->last_cash_report().status == "matched");
        CHECK_FALSE(e.ctx->balance().unverified.has_value());
        CHECK(count_log("\"event\":\"settlement_verified_recovered\"") >= 1);

        bool saw_recovered_ev = false;
        for (const auto& ev : e.events) {
            if (ev.type == "settlement_verified_recovered") saw_recovered_ev = true;
        }
        CHECK(saw_recovered_ev);

        // 4) compute_safe_withdrawable now reports verified balance cleanly
        const auto w2 = engine::compute_safe_withdrawable(*e.ctx, false);
        CHECK(w2["broker_verified"].get<bool>());
        CHECK(w2["safe_withdrawable_usd"].get<double>() == doctest::Approx(5000.0));
    }

    TEST_CASE("P1-3 & P2-2: cold boot and live unsupported never emit false recovery; recovery wakes cash_epoch/backoff") {
        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 10, 0), false);
        e.mock->live_balance_check = true;
        e.set_cash(money("5000"));
        e.settings.reconcile_interval_minutes = 10;
        e.mock->positions = std::vector<broker::BrokerPosition>{};

        broker::BrokerAccountBalance ok;
        ok.currency = "USD";
        ok.available_cash = money("5000");
        ok.total_cash = money("5000");
        ok.buy_settlements_prefunded = true;
        ok.settlement_verified = true;

        engine::MonitorOptions mopt;
        mopt.subscriptions = false;
        mopt.broker_health = false;

        const auto saw_recovered = [&]() {
            for (const auto& ev : e.events) {
                if (ev.type == "settlement_verified_recovered") return true;
            }
            return false;
        };

        // 1) Clean cold boot -> NO spurious settlement_verified_recovered
        e.mock->balance = ok;
        e.events.clear();
        (void)engine::run_account_cycle(*e.ctx, *e.gw, mopt);
        CHECK(e.ctx->last_cash_report().status == "matched");
        CHECK_FALSE(saw_recovered());

        // 2) Live account.balance transiently returns nullopt while positions succeed -> status=="unsupported"
        // Must NOT emit false recovery and MUST stay on 30 s fast re-probe (NOT 10 min)!
        e.mock->balance.reset();
        e.ctx->balance().verified.reset();
        e.ctx->runtime().last_reconcile_mono.reset();
        e.ctx->last_cash_report() = engine::CashReport{};  // "unavailable"
        e.events.clear();
        (void)engine::run_account_cycle(*e.ctx, *e.gw, mopt);
        CHECK(e.ctx->last_cash_report().status == "unsupported");
        CHECK_FALSE(saw_recovered());

        // Seed cash backoff + capture cash_epoch before recovery
        engine::note_cash_block_backoff(*e.ctx, "bot-test", 0);
        e.ctx->balance().fail_until_mono_ms = e.ctx->mono_ms() + 10'000;
        const std::uint64_t epoch_before = e.ctx->balance().cash_epoch;

        // 3) Balance returns -> after 31 s (vs 10 min interval), monitor re-probes, recovers, emits event, wakes backoff/epoch!
        e.mock->balance = ok;
        e.clock.advance_ms(31'000);
        e.events.clear();
        (void)engine::run_account_cycle(*e.ctx, *e.gw, mopt);
        CHECK(e.ctx->last_cash_report().status == "matched");
        CHECK(saw_recovered());
        CHECK(e.ctx->balance().cash_epoch > epoch_before);
        CHECK_FALSE(engine::cash_block_backoff_active(*e.ctx, "bot-test", 0));
    }

    TEST_CASE("engine_alert structured telemetry logs warnings/errors once with secret scrubbing and skips routine events") {
        auto sink = std::make_shared<core::MemoryLogSink>();
        engine::set_engine_logger(std::make_shared<core::Logger>(sink, core::LogLevel::Debug));
        struct LoggerReset {
            ~LoggerReset() { engine::set_engine_logger(nullptr); }
        } reset_logger;

        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 10, 0), false);
        // Critical alert via emit_and_notify -> logged EXACTLY once as error, sensitive account scrubbed
        e.ctx->emit_and_notify(engine::make_event(
            "cash_overdraft_alert",
            engine::Json{{"symbol", "SPCX"}, {"message", "H-9876543210 overdraft detected"}}));
        // Routine event -> NOT logged as engine_alert
        e.ctx->emit(engine::make_event("pools_updated", engine::Json{{"message", "routine"}}));
        // Direct notify warning -> logged once as warn
        e.ctx->notify({engine::make_event(
            "reconcile_mismatch_alert",
            engine::Json{{"message", "deficit"},
                         {"mismatches", engine::Json::array()},
                         {"cash", engine::Json{{"status", "mismatch"}, {"adjusted_diff_usd", -150.25}}}})});
        // Recovery event -> logged as info
        e.ctx->emit_and_notify(engine::make_event("broker_recovered_alert", engine::Json{{"message", "back online"}}));

        int alert_lines = 0;
        bool saw_error_overdraft = false;
        bool saw_warn_mismatch = false;
        bool saw_info_recovery = false;
        for (const auto& ln : sink->lines()) {
            if (ln.find("\"event\":\"engine_alert\"") == std::string::npos) continue;
            ++alert_lines;
            CHECK(ln.find("H-9876543210") == std::string::npos);  // scrubbed!
            if (ln.find("\"alert_kind\":\"cash_overdraft_alert\"") != std::string::npos &&
                ln.find("\"level\":\"error\"") != std::string::npos) {
                saw_error_overdraft = true;
            }
            if (ln.find("\"alert_kind\":\"reconcile_mismatch_alert\"") != std::string::npos &&
                ln.find("\"level\":\"warn\"") != std::string::npos && ln.find("-150.25") != std::string::npos) {
                saw_warn_mismatch = true;
            }
            if (ln.find("\"alert_kind\":\"broker_recovered_alert\"") != std::string::npos &&
                ln.find("\"level\":\"info\"") != std::string::npos) {
                saw_info_recovery = true;
            }
        }
        CHECK(alert_lines == 3);
        CHECK(saw_error_overdraft);
        CHECK(saw_warn_mismatch);
        CHECK(saw_info_recovery);
    }

    TEST_CASE("auto_sync_broker_cash requires two-probe confirmation on large jumps and logs forensic telemetry") {
        auto sink = std::make_shared<core::MemoryLogSink>();
        engine::set_engine_logger(std::make_shared<core::Logger>(sink, core::LogLevel::Debug));
        struct LoggerReset {
            ~LoggerReset() { engine::set_engine_logger(nullptr); }
        } reset_logger;

        m4a::Env e(BrokerType::ShioajiLive, ny("2026-12-11", 1, 51), false);
        auto qb = std::make_shared<QueuedBalanceBroker>(BrokerType::ShioajiLive);
        e.broker = qb;
        e.mock = nullptr;
        e.rebuild();
        e.settings.auto_sync_broker_cash = true;
        e.set_cash(money("5802.48"));

        const auto us_bal = [](const char* amt) {
            broker::BrokerAccountBalance b;
            b.currency = "USD";
            b.available_cash = money(amt);
            b.total_cash = money(amt);
            b.settlement_verified = true;
            b.buy_settlements_prefunded = true;
            return b;
        };

        // 1) Transient 1-tick glitch (+21,973.96 on probe 1, reverts to 5,802.48 on probe 2) -> MUST reject overwrite & invalidate cache
        qb->queue.push_back(us_bal("27776.44"));
        qb->queue.push_back(us_bal("5802.48"));
        const auto rep_glitch = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(qb->balance_calls == 2);
        CHECK(rep_glitch.status == "mismatch");
        CHECK(e.ctx->pools().broker_cash_usd == money("5802.48"));  // NOT poisoned!
        CHECK_FALSE(e.ctx->balance().verified.has_value());          // poisoned cache cleared!

        // 1b) Probe 1 positive total_cash + negative available_cash -> MUST refuse auto-sync cleanly
        broker::BrokerAccountBalance neg_av = us_bal("27776.44");
        neg_av.available_cash = money("-100.00");
        qb->queue.push_back(neg_av);
        const auto rep_neg_av = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(rep_neg_av.status == "mismatch");
        CHECK(e.ctx->pools().broker_cash_usd == money("5802.48"));

        // 2) Sustained deposit (27,776.44 on both probes) -> confirms & aligns cleanly + logs cash_auto_synced & large delta engine_alert
        qb->inner_.balance = us_bal("27776.44");
        const std::int64_t calls_before_conf = qb->balance_calls;
        const auto rep_conf = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(qb->balance_calls == calls_before_conf + 2);
        CHECK(rep_conf.status == "synced");
        CHECK(e.ctx->pools().broker_cash_usd == money("27776.44"));

        // 3) Small normal delta (+$12.50 < max($50, 10%)) -> single probe ONLY, auto-syncs without large-delta alert
        qb->inner_.balance = us_bal("27788.94");
        const std::int64_t calls_before_small = qb->balance_calls;
        const auto rep_small = engine::build_cash_report(*e.ctx, e.ctx->settings(), 0, 0);
        CHECK(qb->balance_calls == calls_before_small + 1);
        CHECK(rep_small.status == "synced");
        CHECK(e.ctx->pools().broker_cash_usd == money("27788.94"));

        bool saw_rejected = false;
        bool saw_unconf_alert = false;
        bool saw_confirmed_sync = false;
        bool saw_large_alert = false;
        for (const auto& ln : sink->lines()) {
            if (ln.find("\"event\":\"cash_auto_sync_rejected_unconfirmed\"") != std::string::npos &&
                ln.find("27,776.44") != std::string::npos) {
                saw_rejected = true;
            }
            if (ln.find("\"alert_kind\":\"cash_auto_sync_unconfirmed_alert\"") != std::string::npos) {
                saw_unconf_alert = true;
            }
            if (ln.find("\"event\":\"cash_auto_synced\"") != std::string::npos &&
                ln.find("\"confirmed_two_probes\":true") != std::string::npos &&
                ln.find("\"broker_total\":\"27,776.44\"") != std::string::npos) {
                saw_confirmed_sync = true;
            }
            if (ln.find("\"alert_kind\":\"cash_auto_sync_large_delta_alert\"") != std::string::npos &&
                ln.find("\"level\":\"warn\"") != std::string::npos) {
                saw_large_alert = true;
            }
        }
        CHECK(saw_rejected);
        CHECK(saw_unconf_alert);
        CHECK(saw_confirmed_sync);
        CHECK(saw_large_alert);
    }
}
