// M5-Fix group EXITS test fixtures (P1-B P1-D P2-15: prior-day Tier-3 carry-over, ex-dividend exit freeze, atomic
// corporate-action dedup).  Everything here is header-only (inline / templates) in namespace m5fix_exits so the group's
// P1 blocks can be moved verbatim into test_m5_audit_fix.cpp next to the other groups' blocks.
#pragma once

#include "m5_support.hpp"

#include "engine/bot_evaluate.hpp"
#include "engine/close_out.hpp"
#include "engine/corp_action_check.hpp"
#include "engine/etf/etf_crud.hpp"
#include "engine/order_sync.hpp"
#include "engine/reservations.hpp"
#include "engine/trailing_exit.hpp"
#include "engine/tw_resting.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

namespace m5fix_exits {

using namespace m5;

// ------------------------------------------------------------------------------------------------ P1-B fixtures
// A TW live bot on `sym` (2000 shares, trailing high 120, stop line 109.2) whose protective exit starts at 10:00 on
// 2026-12-08 (band 97.5-119, print 108): SELL 2000 ROD @ 107 working.  Returns that exit order.
inline storage::OrderRecord start_tw_exit(Env& e, const std::string& sym) {
    e.mock->limits = {px("97.5"), px("119")};
    const auto bot = holding_bot(e, sym, 2000, "100", "120");
    set_quote(e, sym, "108");
    (void)engine::evaluate_bot(*e.ctx, *e.gw, bot.id);
    REQUIRE(e.mock->placed.size() == 1);
    const auto open = e.ledger->list_open_orders();
    REQUIRE(open.size() == 1);
    REQUIRE(open.front().action == core::Action::Sell);
    return open.front();
}

// The next trading morning (2026-12-09 h:m Taipei): today's band 97.2-118.8, today's reference 108 (below the stop line)
// and the broker's positions for `sym` with yd = quantity = `yd` (nullopt: the broker reports no positions at all).
inline void next_morning(Env& e, const std::string& sym, int h, int m, std::optional<std::int64_t> yd) {
    e.clock.set_utc_ms(tpe("2026-12-09", h, m));
    e.mock->limits = {px("97.2"), px("118.8")};
    const std::lock_guard<std::mutex> lock(e.mock->mu);
    e.mock->refs[sym] = px("108");
    if (!yd) {
        e.mock->positions.reset();
        return;
    }
    broker::BrokerPosition p;
    p.symbol = sym;
    p.quantity = Shares::of(*yd);
    p.avg_price = px("100");
    p.last_price = px("108");
    p.yd_quantity = Shares::of(*yd);
    e.mock->positions = std::vector<broker::BrokerPosition>{p};
}

// The 08:30-09:00 pre-open pass of the TW resting engine (resting buys / TPs / the Tier-3 carry-over).
inline std::vector<engine::EngineEvent> preopen_pass(Env& e, const std::string& bot_id) {
    const auto sess = e.ctx->session();
    REQUIRE(sess.is_preopen_auction);
    return engine::place_tw_resting_orders(*e.ctx, *e.gw, bot_id, sess, false);
}

inline void manual_position(Env& e, const char* sym, std::int64_t shares, const char* avg) {
    storage::ManualPosition p;
    p.symbol = sym;
    p.shares = Shares::of(shares);
    p.avg_cost = px(avg);
    p.total_cost_basis = core::notional(px(avg), Shares::of(shares));
    e.ledger->save_manual_position(p, e.ctx->now_iso());
}

inline std::size_t notified_count(const Env& e, const std::string& type) {
    return static_cast<std::size_t>(std::count_if(e.notified.begin(), e.notified.end(), [&](const auto& ev) { return ev.type == type; }));
}

// ------------------------------------------------------------------------------------------- P1-D / P2-15 fixtures
// The Env's MockBroker (final) behind a forwarding IBroker that also serves scripted daily K-bars (what the live TW
// adapter returns from the market data provider: Yahoo daily bars, raw closes).
class KbarBroker final : public broker::IBroker {
public:
    explicit KbarBroker(std::shared_ptr<broker::IBroker> inner) : in_(std::move(inner)) {}
    std::map<std::string, std::vector<storage::KBar>> bars;
    int kbar_calls{0};

    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return in_->broker_type(); }
    broker::BrokerConnectionStatus connect() override { return in_->connect(); }
    void disconnect() override { in_->disconnect(); }
    broker::BrokerConnectionStatus get_status() override { return in_->get_status(); }
    bool is_healthy() override { return in_->is_healthy(); }
    bool check_session_health() override { return in_->check_session_health(); }
    bool ensure_connected() override { return in_->ensure_connected(); }
    void request_relogin() override { in_->request_relogin(); }
    [[nodiscard]] std::uint64_t subscription_epoch() const override { return in_->subscription_epoch(); }
    [[nodiscard]] bool supports_live_balance_check() const override { return in_->supports_live_balance_check(); }
    [[nodiscard]] bool applies_sinopac_maintenance_silence() const noexcept override { return in_->applies_sinopac_maintenance_silence(); }
    std::optional<broker::ApiUsage> get_api_usage(bool force) override { return in_->get_api_usage(force); }
    std::optional<std::int64_t> ca_expire_utc_ms() override { return in_->ca_expire_utc_ms(); }
    feeds::Quote get_quote(const std::string& s) override { return in_->get_quote(s); }
    std::optional<feeds::Quote> get_cached_quote(const std::string& s) override { return in_->get_cached_quote(s); }
    std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> get_cached_quote_with_age(const std::string& s) override {
        return in_->get_cached_quote_with_age(s);
    }
    feeds::Quote get_browse_quote(const std::string& s) override { return in_->get_browse_quote(s); }
    void prefetch_quotes(const std::vector<std::string>& v) override { in_->prefetch_quotes(v); }
    feeds::KbarsResult get_kbars_with_source(const std::string& s, int days, bool, bool, const std::string&) override {
        ++kbar_calls;
        feeds::KbarsResult r;
        const auto it = bars.find(s);
        if (it == bars.end() || it->second.empty()) return r;
        const std::size_t n = std::min<std::size_t>(it->second.size(), static_cast<std::size_t>(std::max(days, 1)));
        r.bars.assign(it->second.end() - static_cast<std::ptrdiff_t>(n), it->second.end());
        r.source = feeds::KbarSource::Yahoo;
        return r;
    }
    std::int64_t sync_subscriptions(const std::vector<std::string>& a, const std::vector<std::string>& b,
                                    const std::vector<std::string>& c) override {
        return in_->sync_subscriptions(a, b, c);
    }
    std::optional<broker::OddLotQuote> get_odd_lot_quote(const std::string& s) override { return in_->get_odd_lot_quote(s); }
    std::optional<broker::QuoteLiveness> quote_liveness(const std::string& s) override { return in_->quote_liveness(s); }
    std::optional<Px> get_reference_price(const std::string& s) override { return in_->get_reference_price(s); }
    std::pair<std::optional<Px>, std::optional<Px>> get_price_limits(const std::string& s) override { return in_->get_price_limits(s); }
    std::optional<broker::MarketOpenEvidence> market_open_evidence() override { return in_->market_open_evidence(); }
    std::optional<bool> probe_market_activity_today() override { return in_->probe_market_activity_today(); }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest& r) override { return in_->place_order(r); }
    std::pair<bool, std::string> cancel_order(const std::string& id) override { return in_->cancel_order(id); }
    std::optional<broker::BrokerTradeStatus> get_order_status(const std::string& id) override { return in_->get_order_status(id); }
    std::map<std::string, broker::BrokerTradeStatus> sync_open_orders(const std::vector<std::string>& ids, bool force) override {
        return in_->sync_open_orders(ids, force);
    }
    std::vector<broker::BrokerTradeStatus> list_all_trades() override { return in_->list_all_trades(); }
    std::optional<std::int64_t> last_order_poll_ok_mono() override { return in_->last_order_poll_ok_mono(); }
    void set_order_callback(std::function<void(const broker::BrokerTradeStatus&)> cb) override { in_->set_order_callback(std::move(cb)); }
    void set_sync_trigger(std::function<void()> t) override { in_->set_sync_trigger(std::move(t)); }
    std::optional<std::vector<broker::BrokerPosition>> list_positions() override { return in_->list_positions(); }
    std::optional<broker::BrokerAccountBalance> get_account_balance() override { return in_->get_account_balance(); }
    std::optional<broker::DispositionInfo> get_disposition_info(const std::string& s) override { return in_->get_disposition_info(s); }
    std::pair<bool, std::string> reserve_stock(const std::string& s, Shares n) override { return in_->reserve_stock(s, n); }
    broker::ReserveStockOutcome reserve_stock_checked(const std::string& s, Shares n) override {
        return in_->reserve_stock_checked(s, n);
    }

private:
    std::shared_ptr<broker::IBroker> in_;
};

// Puts a KbarBroker in front of e.mock and rebuilds the context (set ex_rights_fetcher etc. AFTER this).
inline KbarBroker* install_kbar_broker(Env& e) {
    auto kb = std::make_shared<KbarBroker>(e.broker);
    KbarBroker* raw = kb.get();
    e.broker = kb;
    e.rebuild();
    return raw;
}

inline storage::KBar daily_bar(const char* date, const char* close) {
    storage::KBar b;
    b.time = date;
    b.open = px(close);
    b.high = px(close);
    b.low = px(close);
    b.close = px(close);
    b.volume = 1000;
    return b;
}

// The 13:35 close record of `sym` for `date` (record_tw_closes' kv layout).
inline void record_close(Env& e, const std::string& sym, const char* date, const char* close) {
    engine::Json j = engine::Json::object();
    j["date"] = date;
    j["close"] = engine::px_json(px(close));
    e.ledger->set_kv("tw_close:" + sym, j.dump(), e.ctx->now_iso());
}

// The TWT48U / TPEx schedule the engine fetches (nullopt = every source failed); counts the fetches.
inline void set_schedule(Env& e, std::optional<market::ExRightsSchedule> s, int* fetches = nullptr) {
    e.ctx->runtime().ex_rights_fetcher = [s, fetches] {
        if (fetches != nullptr) ++*fetches;
        return s;
    };
}

// True when today's checked set (kv tw_corporate_action_checked) contains `sym`.
inline bool checked_today(Env& e, const std::string& sym, const std::string& today) {
    const auto raw = e.ledger->get_kv(engine::kCorpCheckedKv);
    if (!raw) return false;
    const auto j = engine::Json::parse(*raw, nullptr, false);
    if (j.is_discarded() || j.value("date", std::string()) != today || !j.contains("symbols")) return false;
    for (const auto& s : j["symbols"]) {
        if (s.is_string() && s.get<std::string>() == sym) return true;
    }
    return false;
}

// P2-15 fault injection: every save of the bot row(s) matching `when` (SQL over NEW.*) aborts until cleared.
inline void fail_bot_saves(Env& e, const std::string& when) {
    e.ledger->db().exec("CREATE TEMP TRIGGER m5fix_fail_bot_save BEFORE UPDATE ON bots WHEN " + when +
                        " BEGIN SELECT RAISE(ABORT, 'm5fix injected save failure'); END;");
}
inline void heal_bot_saves(Env& e) { e.ledger->db().exec("DROP TRIGGER IF EXISTS m5fix_fail_bot_save;"); }

// A two-constituent TW custom ETF (50 / 50, test_m4_audit_fix1_etf.cpp make_etf) and its NAV bot (reference high 100,
// T1 at -5 %: nothing is bought at creation).
inline std::string make_tw_etf(Env& e, const char* a, const char* pa, const char* b, const char* pb) {
    set_quote(e, a, pa);
    set_quote(e, b, pb);
    e.set_cash(money("5000000"));
    engine::etf::CreateEtfRequest r;
    r.ticker = "TW-AI";
    r.name = "雙成分測試籃子";
    r.constituents = {{a, ratio("50"), "", ""}, {b, ratio("50"), "", ""}};
    return engine::etf::create_custom_etf(*e.ctx, r)["id"].get<std::string>();
}
inline storage::BotConfig make_etf_bot(Env& e, const std::string& etf_id) {
    engine::CreateBotRequest req;
    req.custom_etf_id = etf_id;
    req.budget_usd = money("500000");
    req.reference_high = px("100");
    req.buy_drops_pct = {ratio("5"), ratio("10"), ratio("20")};
    return engine::create_bot(*e.ctx, *e.gw, req).bot;
}

inline std::vector<engine::EngineEvent> corp_check_tolerant(Env& e) {
    try {
        return engine::check_tw_corporate_actions(*e.ctx);
    } catch (const std::exception&) {  // the pre-fix code let one symbol's failure escape the whole check
        return {};
    }
}

}  // namespace m5fix_exits
