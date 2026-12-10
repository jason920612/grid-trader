// Wave 0 Re-Audit (V-P0-1, V-P0-2, V-P1-1..V-P1-6, D01-P2-2, D04-P2-6, D07-P2-3) regression suite.
#include "api/app_server.hpp"
#include "core/log.hpp"
#include "core/text.hpp"
#include "engine/account_manager.hpp"
#include "engine/bot_lifecycle.hpp"
#include "engine/broker_health.hpp"
#include "engine/cash_gate.hpp"
#include "engine/cash_sync.hpp"
#include "engine/comp_exec.hpp"
#include "engine/etf/etf_bot_basket.hpp"
#include "engine/etf/etf_bot_plan.hpp"
#include "engine/etf/etf_bot_queue.hpp"
#include "engine/etf/etf_bot_triggers.hpp"
#include "engine/order_gateway.hpp"
#include "engine/pools.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"
#include "m2_http_client.hpp"
#include "m3_mock_http.hpp"
#include "m4a_support.hpp"
#include "m4b_support.hpp"
#include "m4c_api_support.hpp"

#include <asio/thread_pool.hpp>
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace gt;
using namespace std::chrono_literals;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;
using m4a::money;
using m4a::px;
using m4a::ratio;
using m4a::tpe;

broker::BrokerAccountBalance tw_bal(Money bank, std::vector<broker::BrokerSettlement> rows) {
    broker::BrokerAccountBalance b;
    b.currency = "TWD";
    b.available_cash = bank;
    b.total_cash = bank;
    Money net;
    Money pay;
    for (const auto& r : rows) {
        net = net + r.amount;
        if (r.amount.is_negative()) pay = pay + (-r.amount);
    }
    b.pending_payable = pay;
    b.pending_settlement = net;
    b.settlement_verified = true;
    b.buy_settlements_prefunded = false;
    b.settlement_rows = std::move(rows);
    return b;
}

storage::OrderFill make_fill(const std::string& id, const std::string& ord_id, const std::string& sym,
                             const std::string& action, const std::string& created_at, std::int64_t qty, Px price,
                             Money notional, Money fee) {
    storage::OrderFill f;
    f.id = id;
    f.order_id = ord_id;
    f.broker_order_id = "brk-" + id;
    f.symbol = sym;
    f.action = action;
    f.delta_qty = Shares::of(qty);
    f.cum_filled_qty = Shares::of(qty);
    f.fill_price = price;
    f.notional_usd = notional;
    f.fee_usd = fee;
    f.created_at = created_at;
    return f;
}

storage::OrderRecord make_filled_ord(const std::string& id, const std::string& sym, core::Action action,
                                     std::int64_t qty, Px p, const std::string& ts) {
    storage::OrderRecord o;
    o.id = id;
    o.broker_order_id = "brk-" + id;
    o.broker_type = core::BrokerType::ShioajiTwLive;
    o.leg_type = storage::LegType::Spot;
    o.symbol = sym;
    o.action = action;
    o.order_type = storage::OrderKind::Lmt;
    o.tif = storage::TifType::Rod;
    o.quantity = Shares::of(qty);
    o.filled_quantity = Shares::of(qty);
    o.limit_price = p;
    o.fill_price = p;
    o.status = core::OrderStatus::Filled;
    o.submitted_et_date = "2026-12-08";
    o.effective_et_date = "2026-12-08";
    o.created_at = ts;
    o.updated_at = ts;
    return o;
}

class CustomStatusBroker final : public broker::IBroker {
public:
    explicit CustomStatusBroker(core::BrokerType type) : inner_(type) {}
    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return inner_.broker_type(); }
    broker::BrokerConnectionStatus connect() override { return get_status(); }
    void disconnect() override {}
    broker::BrokerConnectionStatus get_status() override {
        auto s = inner_.get_status();
        s.connected = healthy;
        s.degraded = !healthy;
        s.account_id = account_id;
        s.message = message;
        return s;
    }
    bool is_healthy() override { return healthy; }
    feeds::Quote get_quote(const std::string& sym) override { return inner_.get_quote(sym); }
    feeds::KbarsResult get_kbars_with_source(const std::string& s, int d, bool a, bool f, const std::string& i) override {
        return inner_.get_kbars_with_source(s, d, a, f, i);
    }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest& r) override { return inner_.place_order(r); }
    std::pair<bool, std::string> cancel_order(const std::string& id) override { return inner_.cancel_order(id); }
    std::optional<broker::BrokerTradeStatus> get_order_status(const std::string& id) override {
        return inner_.get_order_status(id);
    }
    bool healthy{true};
    std::string account_id;
    std::string message;

private:
    m4a::MockBroker inner_;
};

class SlowConnectBroker final : public broker::IBroker {
public:
    SlowConnectBroker(core::BrokerType type, std::shared_ptr<std::atomic<int>> connects,
                      std::shared_ptr<std::mutex> mu, std::shared_ptr<std::condition_variable> cv,
                      std::shared_ptr<std::atomic<bool>> entered, std::shared_ptr<std::atomic<bool>> release)
        : inner_(type),
          connects_(std::move(connects)),
          mu_(std::move(mu)),
          cv_(std::move(cv)),
          entered_(std::move(entered)),
          release_(std::move(release)) {}

    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return inner_.broker_type(); }
    broker::BrokerConnectionStatus connect() override {
        connects_->fetch_add(1);
        entered_->store(true);
        cv_->notify_all();
        std::unique_lock<std::mutex> lk(*mu_);
        cv_->wait_for(lk, 5s, [&] { return release_->load(); });
        return get_status();
    }
    void disconnect() override {}
    broker::BrokerConnectionStatus get_status() override { return inner_.get_status(); }
    bool is_healthy() override { return inner_.is_healthy(); }
    feeds::Quote get_quote(const std::string& sym) override { return inner_.get_quote(sym); }
    feeds::KbarsResult get_kbars_with_source(const std::string& s, int d, bool a, bool f, const std::string& i) override {
        return inner_.get_kbars_with_source(s, d, a, f, i);
    }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest& r) override { return inner_.place_order(r); }
    std::pair<bool, std::string> cancel_order(const std::string& id) override { return inner_.cancel_order(id); }
    std::optional<broker::BrokerTradeStatus> get_order_status(const std::string& id) override {
        return inner_.get_order_status(id);
    }

private:
    m4a::MockBroker inner_;
    std::shared_ptr<std::atomic<int>> connects_;
    std::shared_ptr<std::mutex> mu_;
    std::shared_ptr<std::condition_variable> cv_;
    std::shared_ptr<std::atomic<bool>> entered_;
    std::shared_ptr<std::atomic<bool>> release_;
};

class GatedHttp final : public feeds::IHttpClient {
public:
    feeds::HttpResult perform(const feeds::HttpRequestSpec& r) override {
        {
            std::unique_lock<std::mutex> lk(mu_);
            requests_.push_back(r);
            ++entered_;
            cv_.notify_all();
            cv_.wait(lk, [&] { return open_; });
        }
        feeds::HttpResult res;
        res.outcome = feeds::HttpOutcome::Ok;
        res.status = next_status.load();
        res.body = res.status == 200 ? "{\"ok\":true}" : "{\"ok\":false}";
        return res;
    }
    void close_gate() {
        const std::lock_guard<std::mutex> lk(mu_);
        open_ = false;
    }
    void open_gate() {
        {
            const std::lock_guard<std::mutex> lk(mu_);
            open_ = true;
        }
        cv_.notify_all();
    }
    bool wait_entered(int n, std::chrono::milliseconds timeout = 5s) {
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, timeout, [&] { return entered_ >= n; });
    }
    std::vector<feeds::HttpRequestSpec> requests() const {
        const std::lock_guard<std::mutex> lk(mu_);
        return requests_;
    }
    std::atomic<int> next_status{200};

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<feeds::HttpRequestSpec> requests_;
    int entered_{0};
    bool open_{true};
};

}  // namespace

TEST_SUITE("wave0.p2_fixes") {
    TEST_CASE("V-P0-1: TW intraday T=2 amount==0 placeholder never hides T+0 buy payable or wipes intraday sell proceeds") {
        // 10:00 TPE on 2026-12-08 (intraday): Shioaji returns 3 rows [{T:0,0},{T:1,0},{T:2,0}]
        const std::vector<broker::BrokerSettlement> three_zeros{
            {"2026-12-08", Money{}, 0, "TWD"},
            {"2026-12-09", Money{}, 1, "TWD"},
            {"2026-12-10", Money{}, 2, "TWD"},
        };

        // Case A: Intraday BUY 1,000,000 TWD + external bank withdrawal of 600,000 TWD -> MUST hard-block CashMismatch!
        {
            m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
            e.set_cash(money("999715"));  // ledger after 1,000,000 buy + 285 discounted fee from 2,000,000
            const auto buy = make_filled_ord("ord-buy-1", "2330", core::Action::Buy, 1000, px("1000"), "2026-12-08T01:30:00Z");
            e.ledger->save_order(buy);
            e.ledger->record_order_fill(
                make_fill("f-buy-1", buy.id, "2330", "BUY", "2026-12-08T01:30:00Z", 1000, px("1000"), money("1000000"), money("285")));

            // User externally withdrew 600,000 TWD -> bank shows 1,400,000 instead of 2,000,000
            e.mock->balance = tw_bal(money("1400000"), three_zeros);
            const auto twp = engine::tw_combined_payable(*e.ctx, *e.mock->balance, e.mock->balance->pending_payable);
            CHECK(twp.statutory == money("1001425"));
            CHECK(twp.net_for_reconcile_statutory == money("-1001425"));

            engine::CashGateOptions opt;
            opt.symbol = "2330";
            const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("100000"), opt);
            CHECK_FALSE(gate.allowed);
            CHECK(gate.block_code == engine::BlockCode::CashMismatch);

            const auto wd = engine::compute_safe_withdrawable(*e.ctx);
            const auto safe_wd = core::parse_money(wd.at("safe_withdrawable_usd").dump()).value_or(money("99999999"));
            CHECK(safe_wd <= money("400000"));
        }

        // Case B: Intraday SELL 500,000 TWD -> bank still 1,000,000, ledger is 1,497,788; MUST NOT trigger CashMismatch
        // and acknowledge_cash_deficit MUST refuse to wipe out the 500k sell proceeds!
        {
            m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
            // Statutory net proceeds of 500,000 sell: 500,000 - 712 (0.1425% fee) - 1,500 (0.3% tax) = 497,788
            e.set_cash(money("1497788"));
            const auto sell = make_filled_ord("ord-sell-1", "2330", core::Action::Sell, 500, px("1000"), "2026-12-08T01:40:00Z");
            e.ledger->save_order(sell);
            e.ledger->record_order_fill(
                make_fill("f-sell-1", sell.id, "2330", "SELL", "2026-12-08T01:40:00Z", 500, px("1000"), money("500000"), money("2212")));

            e.mock->balance = tw_bal(money("1000000"), three_zeros);
            const auto twp = engine::tw_combined_payable(*e.ctx, *e.mock->balance, e.mock->balance->pending_payable);
            CHECK(twp.statutory == Money{});
            CHECK(twp.net_for_reconcile_statutory == money("497788"));

            engine::CashGateOptions opt;
            opt.symbol = "2330";
            const auto gate = engine::evaluate_buy_cash_gate(*e.ctx, money("100000"), opt);
            CHECK(gate.allowed);

            CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出", false, "idem-p0-1b"), engine::EngineError);
        }
    }

    TEST_CASE("V-P0-2: Posted TW same-day buy+sell netting never double-deducts min(S, B)") {
        // 18:00 TPE (post-settlement): Shioaji has posted net T+2 settlement on 2026-12-10
        // Case A: Same-day SELL 900,000 + BUY 800,000 -> net receivable ~+94,878
        {
            m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 18, 0), false);
            const auto sell = make_filled_ord("ord-s-900", "2330", core::Action::Sell, 900, px("1000"), "2026-12-08T01:30:00Z");
            const auto buy = make_filled_ord("ord-b-800", "2330", core::Action::Buy, 800, px("1000"), "2026-12-08T02:00:00Z");
            e.ledger->save_order(sell);
            e.ledger->save_order(buy);
            e.ledger->record_order_fill(
                make_fill("f-s-900", sell.id, "2330", "SELL", "2026-12-08T01:30:00Z", 900, px("1000"), money("900000"), money("3982")));
            e.ledger->record_order_fill(
                make_fill("f-b-800", buy.id, "2330", "BUY", "2026-12-08T02:00:00Z", 800, px("1000"), money("800000"), money("1140")));

            e.set_cash(money("1094878"));  // 1,000,000 + 900,000 - 3,982 - 800,000 - 1,140
            e.mock->balance = tw_bal(money("1000000"), {
                {"2026-12-08", Money{}, 0, "TWD"},
                {"2026-12-09", Money{}, 1, "TWD"},
                {"2026-12-10", money("94878"), 2, "TWD"},
            });
            const auto twp = engine::tw_combined_payable(*e.ctx, *e.mock->balance, e.mock->balance->pending_payable);
            CHECK(twp.statutory == Money{});
            CHECK(twp.net_for_reconcile_statutory == money("94878"));
            engine::CashGateOptions opt;
            opt.symbol = "2330";
            CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100000"), opt).allowed);
        }

        // Case B: Same-day SELL 500,000 + BUY 800,000 -> net payable 303,352 (NOT 801,140!)
        {
            m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 18, 0), false);
            const auto sell = make_filled_ord("ord-s-500", "2330", core::Action::Sell, 500, px("1000"), "2026-12-08T01:30:00Z");
            const auto buy = make_filled_ord("ord-b-800b", "2330", core::Action::Buy, 800, px("1000"), "2026-12-08T02:00:00Z");
            e.ledger->save_order(sell);
            e.ledger->save_order(buy);
            e.ledger->record_order_fill(
                make_fill("f-s-500", sell.id, "2330", "SELL", "2026-12-08T01:30:00Z", 500, px("1000"), money("500000"), money("2212")));
            e.ledger->record_order_fill(
                make_fill("f-b-800b", buy.id, "2330", "BUY", "2026-12-08T02:00:00Z", 800, px("1000"), money("800000"), money("1140")));

            e.set_cash(money("696648"));  // 1,000,000 + 500,000 - 2,212 - 800,000 - 1,140
            e.mock->balance = tw_bal(money("1000000"), {
                {"2026-12-08", Money{}, 0, "TWD"},
                {"2026-12-09", Money{}, 1, "TWD"},
                {"2026-12-10", money("-303352"), 2, "TWD"},
            });
            const auto twp = engine::tw_combined_payable(*e.ctx, *e.mock->balance, e.mock->balance->pending_payable);
            CHECK(twp.statutory == money("303352"));
            CHECK(twp.net_for_reconcile_statutory == money("-303352"));
            engine::CashGateOptions opt;
            opt.symbol = "2330";
            CHECK(engine::evaluate_buy_cash_gate(*e.ctx, money("100000"), opt).allowed);
        }
    }

    TEST_CASE("D01-P2-2: acknowledge_cash_deficit fails closed on sync_open_orders error and corrupt bot blocks it") {
        m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 14, 0), false);
        e.mock->balance = tw_bal(money("500000"), {});
        e.mock->sync_throws = true;
        e.set_cash(money("1000000"));
        // Recently-cancelled order within 5-day late-fill sync window -> triggers sync_open_orders!
        auto recent_cancel = make_filled_ord("ord-late-cancel", "2330", core::Action::Buy, 100, px("1000"), "2026-12-08T01:30:00Z");
        recent_cancel.status = core::OrderStatus::Cancelled;
        recent_cancel.filled_quantity = Shares{};
        e.ledger->save_order(recent_cancel);

        // Must fail closed instead of swallowing sync RPC error!
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出", false, "idem-sync-err"), engine::EngineError);

        // Now sync succeeds, but corrupt bot row exists -> must also refuse!
        e.mock->sync_throws = false;
        e.ledger->db().exec(
            "INSERT INTO bots (id, symbol, status, data, created_at, updated_at) "
            "VALUES ('corrupt-bot-1', '2330', 'active', '{not valid json', '2026-12-08T00:00:00Z', '2026-12-08T00:00:00Z')");
        CHECK_THROWS_AS(engine::acknowledge_cash_deficit(*e.ctx, "轉出", false, "idem-corrupt-bot"), engine::EngineError);
    }

    TEST_CASE("V-P1-1 & V-P1-2: ETF Tier 3 chase survives 6+ reprices; permanent reject halt is never auto-resumed") {
        CHECK(engine::etf::is_resumable_halt(engine::etf::kHaltKill));
        CHECK(engine::etf::is_resumable_halt(engine::etf::kHaltPaused));
        CHECK_FALSE(engine::etf::is_resumable_halt(engine::etf::kHaltRejectPermanent));
        CHECK_FALSE(engine::etf::is_resumable_halt(engine::etf::kHaltRejectCap));
        CHECK_FALSE(engine::etf::is_resumable_halt("連續失敗已達上限（5 次）"));

        m4a::Env e(core::BrokerType::Paper, m4a::ny("2026-12-08", 10, 30), false);
        e.set_cash(money("100000"));
        m4b::set_quote(e, "NVDA", "100");

        storage::CustomEtf etf;
        etf.id = "etf-v-p1-12";
        etf.ticker = "AIX";
        etf.name = "AI Test";
        etf.broker_mode = core::BrokerType::Paper;
        storage::EtfConstituent c;
        c.symbol = "NVDA";
        c.name_zh = "Nvidia";
        c.target_weight_pct = ratio("100");
        c.shares = Shares::of(10);
        c.avg_cost = px("100");
        c.total_cost_basis = money("1000");
        etf.constituents = {c};
        e.ledger->save_custom_etf(etf, e.ctx->now_iso());

        // V-P1-1: Tier 3 chase with high attempts count and empty last_error must NOT be halted by queue_etf_gaps
        {
            storage::BotConfig bot;
            bot.id = "bot-etf-t3";
            bot.name = "ETF T3";
            bot.symbol = "AIX";
            bot.custom_etf_id = etf.id;
            bot.broker_mode = core::BrokerType::Paper;
            bot.status = core::BotStatus::Trailing;
            bot.budget_usd = money("10000");
            bot.total_shares = Shares::of(10);
            bot.avg_cost = px("100");
            bot.total_cost_basis = money("1000");
            bot.trailing_armed = true;
            bot.trailing_high_price = px("120");
            bot.etf_constituents = {c};
            bot.tranches.clear();
            storage::TakeProfitTierState t3;
            t3.tier = 3;
            t3.label = "TP3";
            t3.status = core::TierStatus::Submitted;
            t3.etf_fired_date = "2026-12-08";
            t3.etf_basket_id = "etf-bsk-t3";
            storage::EtfBasketLeg leg;
            leg.symbol = "NVDA";
            leg.planned_shares = Shares::of(10);
            leg.filled_shares = Shares::of(0);
            leg.attempts = 8;  // > kMaxEtfLegAttempts (5), healthy chase (last_error empty)
            t3.etf_legs = {leg};
            bot.tp_tiers = {t3};
            e.ledger->save_bot(bot, e.ctx->now_iso());

            e.mock->quotes["NVDA"] = px("100");
            (void)engine::etf::queue_etf_gaps(*e.ctx, bot.id);
            const auto after = e.ledger->get_bot(bot.id).value();
            CHECK(after.tp_tiers[0].etf_legs[0].halt_reason.empty());
            CHECK_FALSE(e.ledger->list_compensation_orders().empty());
        }

        // V-P1-2: Permanently reject-halted buy tranche is NOT auto-resumed by evaluate_etf_bot; manual resume clears it
        {
            storage::BotConfig bot;
            bot.id = "bot-etf-halt";
            bot.name = "ETF Halt";
            bot.symbol = "AIX";
            bot.custom_etf_id = etf.id;
            bot.broker_mode = core::BrokerType::Paper;
            bot.status = core::BotStatus::Monitoring;
            bot.budget_usd = money("10000");
            storage::TrancheState tr;
            tr.index = 1;
            tr.trigger_price = px("120");
            tr.allocated_usd = money("5000");
            tr.status = core::TrancheStatus::Waiting;
            tr.etf_fired_date = "2026-12-08";
            tr.etf_basket_id = "etf-bsk-halt";
            storage::EtfBasketLeg leg;
            leg.symbol = "NVDA";
            leg.planned_shares = Shares::of(10);
            leg.filled_shares = Shares::of(0);
            leg.attempts = 5;
            leg.last_error = "永久拒單";
            leg.halt_reason = std::string(engine::etf::kHaltRejectPermanent);
            tr.etf_legs = {leg};
            bot.tranches = {tr};
            bot.tp_tiers.clear();
            e.ledger->save_bot(bot, e.ctx->now_iso());

            const auto orders_before = e.ledger->list_orders(100).size();
            (void)engine::etf::evaluate_etf_bot(*e.ctx, *e.gw, bot.id);
            CHECK(e.ledger->list_orders(100).size() == orders_before);
            const auto still = e.ledger->get_bot(bot.id).value();
            CHECK(still.tranches[0].etf_legs[0].halt_reason == engine::etf::kHaltRejectPermanent);

            // Kill-switch halt must NOT downgrade a permanent reject halt into a resumable halt
            engine::etf::halt_baskets(*e.ctx, bot.id, std::string(engine::etf::kHaltKill));
            CHECK(e.ledger->get_bot(bot.id)->tranches[0].etf_legs[0].halt_reason == engine::etf::kHaltRejectPermanent);

            (void)engine::set_bot_paused(*e.ctx, bot.id, true);
            (void)engine::set_bot_paused(*e.ctx, bot.id, false);
            const auto resumed = e.ledger->get_bot(bot.id).value();
            CHECK(resumed.tranches[0].etf_legs[0].halt_reason == engine::etf::kHaltPaused);
            CHECK(resumed.tranches[0].etf_legs[0].attempts == 0);
        }
    }

    TEST_CASE("V-P1-3: comp_exec sets next_retry_at on cash defer and wakes immediately on patch_pools") {
        m4a::Env e(core::BrokerType::Paper, m4a::ny("2026-12-08", 10, 0), false);
        e.set_cash(money("50"));  // insufficient for 1 share @ $100
        m4b::set_quote(e, "NVDA", "100");
        e.mock->quotes["NVDA"] = px("100");

        storage::QueuedCompensationOrder comp;
        comp.id = "comp-cash-defer-1";
        comp.symbol = "NVDA";
        comp.action = core::Action::Buy;
        comp.quantity = Shares::of(1);
        comp.max_buy_limit_price = px("105");
        comp.cap_mode = storage::CapMode::Fixed;
        comp.order_type = storage::OrderKind::Lmt;
        comp.tif = storage::TifType::Day;
        comp.leg_type = storage::LegType::Spot;
        comp.status = core::CompStatus::Queued;
        comp.created_at = e.ctx->now_iso();
        e.ledger->save_compensation_order(comp, e.ctx->now_iso());

        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        const auto after1 = e.ledger->get_compensation_order(comp.id).value();
        CHECK(after1.status == core::CompStatus::Queued);
        CHECK(after1.cash_deferred);
        REQUIRE(after1.next_retry_at.has_value());
        const auto retry1 = *after1.next_retry_at;

        // 1 second later with no funding change -> skips without bumping retry_count or next_retry_at
        e.clock.advance_ms(1'000);
        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        const auto after2 = e.ledger->get_compensation_order(comp.id).value();
        CHECK(after2.retry_count == after1.retry_count);
        CHECK(after2.next_retry_at == std::optional<std::string>(retry1));

        // Funding arrives via patch_pools() -> bumps cash_epoch -> wakes immediately!
        engine::PoolPatch patch;
        patch.broker_cash_usd = money("500");
        (void)engine::patch_pools(*e.ctx, patch);
        e.clock.advance_ms(1'000);
        (void)engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.ledger->get_compensation_order(comp.id).value().status == core::CompStatus::Executed);
    }

    TEST_CASE("V-P1-4: reload_broker serializes on strand without divergence and /api/broker/reconnect deduplicates (409)") {
        // 1) Concurrent reload_broker calls keep broker_of(a) == ctx.broker_ptr()
        {
            m4capi::TempDir dir("reload_race");
            storage::DataStore store(storage::DataStoreOptions{dir.path()});
            core::SystemClock clk;
            market::TwseCalendarRegistry cal;
            asio::thread_pool pool(4);
            std::atomic<int> seq{0};
            auto provider = [&](core::BrokerType a) -> std::shared_ptr<broker::IBroker> {
                auto b = std::make_shared<CustomStatusBroker>(a);
                b->account_id = "ACC-" + std::to_string(++seq);
                return b;
            };
            engine::AccountManagerDeps deps;
            deps.store = &store;
            deps.brokers = provider;
            deps.executor = pool.get_executor();
            deps.clock = &clk;
            deps.calendar = &cal;
            deps.marker_dir = dir.path();
            deps.accounts = {core::BrokerType::Paper};
            engine::AccountManager mgr(std::move(deps));
            (void)mgr.start();

            std::vector<std::future<broker::BrokerConnectionStatus>> futs;
            for (int i = 0; i < 6; ++i) {
                futs.push_back(std::async(std::launch::async, [&] {
                    return mgr.reload_broker(core::BrokerType::Paper, true);
                }));
            }
            for (auto& f : futs) (void)f.get();

            const auto mgr_br = mgr.broker_of(core::BrokerType::Paper);
            const auto strand_br = mgr.actor(core::BrokerType::Paper).post_sync(
                [](engine::EngineContext& ctx, engine::OrderGateway&) { return ctx.broker_ptr(); });
            CHECK(mgr_br.get() == strand_br.get());
            mgr.shutdown();
            pool.join();
        }

        // 2) Concurrent POST /api/broker/reconnect returns 409 for duplicate in-flight click
        {
            m4capi::TempDir data("recon_d");
            m4capi::TempDir dist("recon_s");
            std::filesystem::create_directories(dist.path() / "assets");
            std::ofstream(dist.path() / "index.html") << "<!doctype html>";
            auto connects = std::make_shared<std::atomic<int>>(0);
            auto mu = std::make_shared<std::mutex>();
            auto cv = std::make_shared<std::condition_variable>();
            auto entered = std::make_shared<std::atomic<bool>>(false);
            auto release = std::make_shared<std::atomic<bool>>(false);

            api::AppServerConfig c;
            c.host = "127.0.0.1";
            c.port = 0;
            c.data_dir = data.path();
            c.static_dir = dist.path();
            c.monitor = false;
            c.offline = true;
            c.sidecars = false;
            c.http_workers = 8;
            c.market_http = std::make_shared<m3test::MockHttp>();
            c.telegram_http = std::make_shared<m3test::MockHttp>();
            c.env = [](std::string_view) -> std::optional<std::string> { return std::nullopt; };
            c.broker_override = [=](core::BrokerType a) -> std::shared_ptr<broker::IBroker> {
                if (a == core::BrokerType::ShioajiSim) {
                    return std::make_shared<SlowConnectBroker>(a, connects, mu, cv, entered, release);
                }
                return std::make_shared<m4a::MockBroker>(a);
            };
            api::AppServer srv(c);
            srv.start();
            const auto port = srv.port();
            const m2test::Headers hdrs{{"X-Account-Id", "shioaji_sim"},
                                       {"Origin", "http://127.0.0.1:" + std::to_string(port)},
                                       {"Content-Type", "application/json"}};

            auto first = std::async(std::launch::async, [&] {
                return m2test::request(port, "POST", "/api/broker/reconnect", hdrs, "{}");
            });
            {
                std::unique_lock<std::mutex> lk(*mu);
                REQUIRE(cv->wait_for(lk, 5s, [&] { return entered->load(); }));
            }
            const auto dup = m2test::request(port, "POST", "/api/broker/reconnect", hdrs, "{}");
            CHECK(dup.status == 409);

            release->store(true);
            cv->notify_all();
            CHECK(first.get().status == 200);
            CHECK(connects->load() == 1);
            srv.stop();
        }
    }

    TEST_CASE("V-P1-5 & D07-P2-3: broker masking, SDK error sanitizer, broker_health & Telegram egress scrubbing") {
        CHECK(core::text::mask_broker_account_id("S-", "9876543") == "S-****6543");
        CHECK(core::text::mask_broker_account_id("H-", "H001234") == "H-****1234");
        CHECK(core::text::mask_broker_account_id("S-", "1234") == "S-****");
        CHECK(core::text::mask_broker_account_id("S-", "") == "S-CONNECTED");
        CHECK(core::is_secret_key("broker_account_id"));
        CHECK(core::is_secret_key("ca_passwd"));

        const std::string raw =
            "CA failed: /home/trader/certs/Sinopac_A123456789.pfx person_id=A123456789 S-9876543 H-H001234 "
            "api_key=MYKEY9999 bot12345678:AAHsecretTokenValue_123456";
        const std::string clean = core::text::sanitize_sensitive_text(raw, {"MYKEY9999"});
        CHECK(clean.find("A123456789") == std::string::npos);
        CHECK(clean.find(".pfx") == std::string::npos);
        CHECK(clean.find("9876543") == std::string::npos);
        CHECK(clean.find("H001234") == std::string::npos);
        CHECK(clean.find("MYKEY9999") == std::string::npos);
        CHECK(clean.find("AAHsecretTokenValue") == std::string::npos);
        CHECK(clean.find("S-****6543") != std::string::npos);
        CHECK(clean.find("H-****1234") != std::string::npos);

        // broker_health transition alerts must never emit raw account IDs or CA paths
        m4a::Env e(core::BrokerType::ShioajiTwLive, tpe("2026-12-08", 10, 0), false);
        auto cb = std::make_shared<CustomStatusBroker>(core::BrokerType::ShioajiTwLive);
        cb->healthy = false;
        cb->account_id = "S-9876543";
        cb->message = "FileNotFoundError: /home/trader/certs/Sinopac_B223456789.pfx";
        e.ctx->replace_broker(cb);

        const auto down_ev = engine::report_broker_health_transition(*e.ctx);
        REQUIRE(down_ev.has_value());
        const std::string down_msg = down_ev->payload["message"].get<std::string>();
        CHECK(down_msg.find(".pfx") == std::string::npos);
        CHECK(down_msg.find("B223456789") == std::string::npos);

        cb->healthy = true;
        const auto up_ev = engine::report_broker_health_transition(*e.ctx);
        REQUIRE(up_ev.has_value());
        const std::string up_msg = up_ev->payload["message"].get<std::string>();
        CHECK(up_msg.find("9876543") == std::string::npos);
        CHECK(up_msg.find("S-****6543") != std::string::npos);
    }

    TEST_CASE("V-P1-6: Telegram P0 lane evicts normal chatter, delivers first, preserves dedupe on drop, drains P0 on stop") {
        auto h = std::make_shared<GatedHttp>();
        auto sink = std::make_shared<core::MemoryLogSink>();
        notify::NotifierOptions o;
        o.queue_capacity = 3;
        o.min_send_interval = 0ms;
        o.requeue_base = 5ms;
        o.requeue_cap = 20ms;
        o.max_attempts = 1;
        o.dedupe_window = 5s;
        o.logger = std::make_shared<const core::Logger>(sink, core::LogLevel::Debug);

        const notify::TelegramCredentials creds{"123456789:AAHsecretPartOfTheToken_x-y", "-100123"};
        notify::TelegramNotifier n(h, [&] { return creds; }, o);

        h->close_gate();
        CHECK(n.enqueue_html("in-flight"));
        REQUIRE(h->wait_entered(1));

        CHECK(n.enqueue_html("norm-1"));
        CHECK(n.enqueue_html("norm-2"));
        CHECK(n.enqueue_html("norm-3"));
        CHECK_FALSE(n.enqueue_html("norm-4"));
        CHECK(n.stats().dropped_full == 1);

        CHECK(n.enqueue_html("P0-KILL-SWITCH S-9876543 /home/trader/ca.pfx", true));
        CHECK(n.stats().dropped_full == 2);

        h->open_gate();
        REQUIRE(n.wait_idle(5s));

        const auto reqs = h->requests();
        REQUIRE(reqs.size() == 4);
        const std::string p0_text = nlohmann::json::parse(reqs[1].body)["text"].get<std::string>();
        CHECK(p0_text.find("P0-KILL-SWITCH") != std::string::npos);
        CHECK(p0_text.find("9876543") == std::string::npos);
        CHECK(p0_text.find("S-****6543") != std::string::npos);
        CHECK(p0_text.find(".pfx") == std::string::npos);
        CHECK(nlohmann::json::parse(reqs[2].body)["text"] == "norm-2");
        CHECK(nlohmann::json::parse(reqs[3].body)["text"] == "norm-3");

        // Retrying previously dropped "norm-4" within dedupe_window MUST succeed (recent_ was NOT poisoned on drop!)
        CHECK(n.enqueue_html("norm-4"));
        REQUIRE(n.wait_idle(5s));
        CHECK(n.stats().sent == 5);

        // Shutdown bounded P0 drain: critical alert queued while worker is busy is drained on stop()
        h->close_gate();
        CHECK(n.enqueue_html("busy-before-stop"));
        REQUIRE(h->wait_entered(6));
        CHECK(n.enqueue_html("normal-dropped-on-stop", false));
        CHECK(n.enqueue_html("P0-STOP-DRAIN", true));
        auto stopper = std::async(std::launch::async, [&] { n.stop(); });
        std::this_thread::sleep_for(30ms);
        h->open_gate();
        REQUIRE(stopper.wait_for(5s) == std::future_status::ready);
        stopper.get();
        CHECK(n.stats().sent == 7);
        CHECK(n.stats().dropped_stopped == 1);
    }
}
