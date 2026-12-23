// M4-A scenario-test support: temp SQLite ledgers, a fault-injecting IBroker, the paper rig and an EngineContext
// environment with captured events / notifications.  Header-only (each test file includes it once).
#pragma once

#include "doctest_include.hpp"

#include "broker/paper_broker.hpp"
#include "core/civil_time.hpp"
#include "engine/engine_context.hpp"
#include "engine/order_gateway.hpp"
#include "m3_mock_http.hpp"

#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace m4a {

using namespace gt;
using core::Money;
using core::Px;
using core::Ratio;
using core::Shares;

inline Px px(const char* s) { return core::parse_px(s).value(); }
inline Money money(const char* s) { return core::parse_money(s).value(); }
inline Ratio ratio(const char* s) { return core::parse_ratio(s).value(); }
inline std::int64_t ny(const char* d, int h, int m = 0) {
    return core::from_new_york({core::parse_iso_date(d).value(), {h, m, 0, 0}});
}
inline std::int64_t tpe(const char* d, int h, int m = 0) {
    return core::from_taipei({core::parse_iso_date(d).value(), {h, m, 0, 0}});
}

class TempDir {
public:
    TempDir() {
        static std::atomic<int> n{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() / ("gt_m4a_" + std::to_string(stamp) + "_" + std::to_string(++n));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

// Fault-injecting broker: scripted place results, exceptions (timeouts), statuses, trades, balances, positions.
class MockBroker final : public broker::IBroker {
public:
    explicit MockBroker(core::BrokerType t) : type_(t) {}
    [[nodiscard]] core::BrokerType broker_type() const noexcept override { return type_; }
    broker::BrokerConnectionStatus connect() override { return get_status(); }
    void disconnect() override {}
    broker::BrokerConnectionStatus get_status() override {
        broker::BrokerConnectionStatus s;
        s.broker_type = type_;
        s.connected = healthy;
        s.degraded = !healthy;
        s.message = healthy ? "mock ok" : "mock connection lost";
        s.market = core::market_of(type_);
        return s;
    }
    bool is_healthy() override { return healthy && !resync_pending; }
    bool session_connected_for_recovery() override { return healthy; }
    [[nodiscard]] std::int64_t session_generation() const noexcept override { return session_gen; }
    void complete_strand_resync(std::int64_t expected_gen) override {
        const std::lock_guard<std::mutex> lock(mu);
        if (healthy && resync_pending && session_gen == expected_gen) {
            resync_pending = false;
            ++resync_completed_calls;
        }
    }
    void acknowledge_order_sync_clean(std::int64_t) override {
        const std::lock_guard<std::mutex> lock(mu);
        ++ack_clean_calls;
    }
    void set_sync_trigger(std::function<void()> trig) override {
        const std::lock_guard<std::mutex> lock(mu);
        sync_trigger = std::move(trig);
    }
    void fire_sync_trigger() {
        std::function<void()> t;
        {
            const std::lock_guard<std::mutex> lock(mu);
            t = sync_trigger;
        }
        if (t) t();
    }
    [[nodiscard]] bool supports_live_balance_check() const override { return live_balance_check; }
    feeds::Quote get_quote(const std::string& symbol) override {
        if (quote_hook) {  // M5: e.g. the QuoteBoard tape (set before the broker is shared; read-only afterwards)
            if (auto q = quote_hook(symbol)) return *q;
        }
        const std::lock_guard<std::mutex> lock(mu);
        if (const auto fq = full_quotes.find(symbol); fq != full_quotes.end()) {
            feeds::Quote q = fq->second;
            if (q.ts_utc_ms == 0 && clock != nullptr && q.rth_session_ready && !q.is_stale) q.ts_utc_ms = clock->now_utc_ms();
            return q;
        }
        feeds::Quote q;
        q.symbol = symbol;
        const auto it = quotes.find(symbol);
        q.price = it == quotes.end() ? Px{} : it->second;
        q.prev_close = q.price;
        q.source = core::market_of(type_) == core::Market::TW ? feeds::QuoteSource::ShioajiTw : feeds::QuoteSource::ShioajiUs;
        q.origin = feeds::QuoteOrigin::StreamTick;  // M4-Fix-2 P1-14: a verified RTH stream print (explicit flags)
        q.rth_session_ready = true;
        if (clock != nullptr) q.ts_utc_ms = clock->now_utc_ms();
        return q;
    }
    feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
    broker::BrokerOrderResult place_order(const broker::BrokerOrderRequest& r) override {
        {
            const std::lock_guard<std::mutex> lock(mu);
            ++place_calls;
            placed.push_back(r);
        }
        if (on_place) on_place(r);
        if (throw_on_place) throw std::runtime_error("sidecar RPC timeout (transport lost)");
        const std::lock_guard<std::mutex> lock(mu);
        if (!results.empty()) {
            auto x = results.front();
            results.pop_front();
            if (!x.broker_order_id.empty()) placed_by_id[x.broker_order_id] = r;
            return x;
        }
        broker::BrokerOrderResult ok;
        ok.status = broker::OrderOutcome::Submitted;
        ok.broker_order_id = "MOCK-" + std::to_string(place_calls);
        ok.message = "mock accepted";
        if (clock != nullptr) {
            auto& trade = ok.initial_trade.emplace();
            trade.broker_order_id = ok.broker_order_id;
            trade.symbol = r.symbol.value();
            trade.action = r.action;
            trade.has_action = true;
            trade.status = broker::TradeStatus::Submitted;
            trade.order_qty = r.quantity;
            trade.order_datetime_ms = clock->now_utc_ms();
        }
        placed_by_id[ok.broker_order_id] = r;
        return ok;
    }
    std::pair<bool, std::string> cancel_order(const std::string& id) override {
        ++cancel_calls;
        if (cancel_throws) throw std::runtime_error("cancel RPC timeout");
        last_cancel_id = id;
        return cancel_result;
    }
    std::pair<bool, std::string> cancel_order_with_hint(const std::string& id, const broker::IBroker::CancelTargetHint& hint) override {
        last_cancel_hint = hint;
        return cancel_order(id);
    }
    broker::BrokerCancelOutcome cancel_order_checked(const std::string& id, const broker::IBroker::CancelTargetHint& hint,
                                                     bool /*force_through_price_conflict*/ = false) override {
        last_cancel_hint = hint;
        auto [ok, msg] = cancel_order(id);
        if (cancel_observation) return *cancel_observation;
        const auto disp = cancel_dispatch_override.value_or(
            ok ? broker::CancelDispatchState::Dispatched : broker::CancelDispatchState::Unknown);
        return {ok, std::move(msg), disp};
    }
    std::optional<broker::BrokerTradeStatus> get_order_status(const std::string& id) override {
        const std::lock_guard<std::mutex> lock(mu);
        const auto it = statuses.find(id);
        if (it == statuses.end()) return std::nullopt;
        return it->second;
    }
    std::map<std::string, broker::BrokerTradeStatus> sync_open_orders(const std::vector<std::string>& ids, bool) override {
        ++sync_calls;
        if (sync_throws) throw std::runtime_error("sync failed");
        const std::lock_guard<std::mutex> lock(mu);
        std::map<std::string, broker::BrokerTradeStatus> out;
        for (const auto& id : ids) {
            const auto it = statuses.find(id);
            if (it != statuses.end()) out.emplace(id, it->second);
        }
        return out;
    }
    std::vector<broker::BrokerTradeStatus> list_all_trades() override {
        ++list_trades_calls;
        if (list_trades_throws) throw std::runtime_error("mock list_all_trades RPC failed");
        return all_trades;
    }
    std::optional<std::vector<broker::BrokerPosition>> list_positions() override {
        ++list_positions_calls;
        return positions;
    }
    std::optional<broker::BrokerAccountBalance> get_account_balance() override {
        ++balance_calls;
        if (on_balance_call) on_balance_call();
        return balance;
    }
    std::pair<std::optional<Px>, std::optional<Px>> get_price_limits(const std::string&) override {
        if (limits_throws) throw std::runtime_error("mock contract not ready");
        return limits;
    }
    std::optional<broker::QuoteLiveness> quote_liveness(const std::string&) override { return liveness_override; }
    std::optional<broker::BestBidAsk> get_best_bid_ask(const std::string& s) override {
        const std::lock_guard<std::mutex> lock(mu);
        const auto it = best_bid_asks.find(s);
        return it == best_bid_asks.end() ? std::nullopt : std::optional<broker::BestBidAsk>(it->second);
    }
    std::optional<feeds::Quote> verify_live_snapshot_quote(const std::string& s) override {
        const std::lock_guard<std::mutex> lock(mu);
        ++verify_snapshot_calls;
        if (on_snapshot_call) on_snapshot_call();
        const auto it = snapshot_quotes.find(s);
        if (it == snapshot_quotes.end()) return std::nullopt;
        feeds::Quote q = it->second;
        if (q.ts_utc_ms == 0 && clock != nullptr && !q.is_stale) q.ts_utc_ms = clock->now_utc_ms();
        return q;
    }
    std::optional<broker::OddLotQuote> get_odd_lot_quote(const std::string& s) override {
        const std::lock_guard<std::mutex> lock(mu);
        const auto it = odd_quotes.find(s);
        return it == odd_quotes.end() ? std::nullopt : std::optional<broker::OddLotQuote>(it->second);
    }
    // ---- M4-B surfaces (defaults = the IBroker base behaviour) ----
    std::pair<std::optional<feeds::Quote>, std::optional<std::int64_t>> get_cached_quote_with_age(const std::string& s) override {
        {
            const std::lock_guard<std::mutex> lock(mu);
            if (full_quotes.count(s) == 0 && quotes.count(s) == 0) return {std::nullopt, std::nullopt};
        }
        return {get_quote(s), std::int64_t{0}};
    }
    std::optional<Px> get_reference_price(const std::string& s) override {
        const std::lock_guard<std::mutex> lock(mu);
        const auto it = refs.find(s);
        return it == refs.end() ? std::nullopt : std::optional<Px>(it->second);
    }
    std::optional<broker::DispositionInfo> get_disposition_info(const std::string& s) override {
        const std::lock_guard<std::mutex> lock(mu);
        const auto it = dispositions.find(s);
        return it == dispositions.end() ? std::nullopt : std::optional<broker::DispositionInfo>(it->second);
    }
    std::pair<bool, std::string> reserve_stock(const std::string& s, Shares n) override {
        const std::lock_guard<std::mutex> lock(mu);
        reserves.emplace_back(s, n.count());
        if (reserve_throws) throw std::runtime_error("reserve RPC timeout");
        return reserve_result;
    }
    broker::ReserveStockOutcome reserve_stock_checked(const std::string& s, Shares n) override {
        const std::lock_guard<std::mutex> lock(mu);
        reserves.emplace_back(s, n.count());
        if (reserve_throws) throw std::runtime_error("reserve RPC timeout");
        if (reserve_outcome_kind) return {*reserve_outcome_kind, reserve_result.second};
        if (reserve_result.first) return {broker::ReserveOutcomeKind::Accepted, reserve_result.second};
        const bool unk = reserve_result.second.find("結果不明") != std::string::npos ||
                         reserve_result.second.find("逾時") != std::string::npos;
        return {unk ? broker::ReserveOutcomeKind::OutcomeUnknown : broker::ReserveOutcomeKind::Rejected,
                reserve_result.second};
    }
    std::optional<std::map<std::string, core::Shares>> list_reserved_stocks() override {
        const std::lock_guard<std::mutex> lock(mu);
        ++list_reserved_calls;
        return reserved_stocks;
    }
    std::optional<std::vector<broker::ReserveStockDetailItem>> list_reserve_details() override {
        const std::lock_guard<std::mutex> lock(mu);
        ++list_reserve_details_calls;
        return reserve_details;
    }
    std::optional<broker::MarketOpenEvidence> market_open_evidence() override { return evidence; }
    std::optional<bool> probe_market_activity_today() override {
        ++probe_calls;
        return probe;
    }
    std::int64_t sync_subscriptions(const std::vector<std::string>& symbols, const std::vector<std::string>&,
                                    const std::vector<std::string>& odd) override {
        const std::lock_guard<std::mutex> lock(mu);
        sub_calls.push_back(symbols);
        last_odd = odd;
        return static_cast<std::int64_t>(symbols.size());
    }
    std::map<std::string, feeds::Quote> full_quotes;
    std::map<std::string, feeds::Quote> snapshot_quotes;
    std::int64_t verify_snapshot_calls{0};
    std::function<void()> on_snapshot_call;
    std::map<std::string, broker::BestBidAsk> best_bid_asks;
    std::map<std::string, broker::OddLotQuote> odd_quotes;
    std::map<std::string, Px> refs;
    std::map<std::string, broker::DispositionInfo> dispositions;
    std::vector<std::pair<std::string, std::int64_t>> reserves;
    std::pair<bool, std::string> reserve_result{true, "預收券成功"};
    std::optional<broker::ReserveOutcomeKind> reserve_outcome_kind;
    bool reserve_throws{false};
    std::optional<std::map<std::string, core::Shares>> reserved_stocks;
    std::optional<std::vector<broker::ReserveStockDetailItem>> reserve_details;
    std::int64_t list_reserved_calls{0};
    std::int64_t list_reserve_details_calls{0};
    std::optional<broker::MarketOpenEvidence> evidence;
    std::optional<bool> probe;
    std::int64_t probe_calls{0};
    std::vector<std::vector<std::string>> sub_calls;
    std::vector<std::string> last_odd;
    void set_order_callback(std::function<void(const broker::BrokerTradeStatus&)> cb) override {
        const std::lock_guard<std::mutex> lock(mu);
        callback = std::move(cb);
    }
    void push(const broker::BrokerTradeStatus& st) {
        std::function<void(const broker::BrokerTradeStatus&)> cb;
        {
            const std::lock_guard<std::mutex> lock(mu);
            cb = callback;
        }
        if (cb) cb(st);
    }
    void set_status(const std::string& id, broker::TradeStatus s, std::int64_t order_qty, std::int64_t filled,
                    std::optional<Px> avg = std::nullopt, const std::string& sym = "", core::Action a = core::Action::Buy) {
        const std::lock_guard<std::mutex> lock(mu);
        broker::BrokerTradeStatus t;
        t.broker_order_id = id;
        t.symbol = sym;
        t.action = a;
        if (t.symbol.empty()) {
            if (const auto pit = placed_by_id.find(id); pit != placed_by_id.end()) {
                t.symbol = pit->second.symbol.value();
                t.action = pit->second.action;
            }
        }
        t.has_action = true;
        t.status = s;
        t.order_qty = Shares::of(order_qty);
        t.filled_qty = Shares::of(filled);
        t.avg_fill_price = avg;
        if (clock != nullptr) t.order_datetime_ms = clock->now_utc_ms();
        statuses[id] = t;
    }

    core::BrokerType type_;
    const core::IClock* clock{nullptr};
    std::mutex mu;
    bool healthy{true};
    bool resync_pending{false};
    std::int64_t session_gen{1};
    std::int64_t resync_completed_calls{0};
    std::int64_t ack_clean_calls{0};
    std::function<void()> sync_trigger;
    std::function<void()> on_balance_call;
    bool live_balance_check{false};
    bool throw_on_place{false};
    bool cancel_throws{false};
    bool sync_throws{false};
    bool list_trades_throws{false};
    bool limits_throws{false};
    std::map<std::string, Px> quotes;
    std::deque<broker::BrokerOrderResult> results;
    std::vector<broker::BrokerOrderRequest> placed;
    std::map<std::string, broker::BrokerOrderRequest> placed_by_id;
    std::int64_t place_calls{0};
    std::int64_t cancel_calls{0};
    std::int64_t sync_calls{0};
    std::int64_t balance_calls{0};
    std::int64_t list_trades_calls{0};
    std::int64_t list_positions_calls{0};
    std::string last_cancel_id;
    std::pair<bool, std::string> cancel_result{true, "cancel sent"};
    std::optional<broker::BrokerCancelOutcome> cancel_observation;
    std::optional<broker::CancelDispatchState> cancel_dispatch_override;
    std::map<std::string, broker::BrokerTradeStatus> statuses;
    std::vector<broker::BrokerTradeStatus> all_trades;
    std::optional<std::vector<broker::BrokerPosition>> positions;
    std::optional<broker::BrokerAccountBalance> balance;
    std::pair<std::optional<Px>, std::optional<Px>> limits;
    std::optional<broker::QuoteLiveness> liveness_override;
    std::function<void(const broker::BrokerOrderRequest&)> on_place;
    std::function<void(const broker::BrokerTradeStatus&)> callback;
    std::function<std::optional<feeds::Quote>(const std::string&)> quote_hook;  // consulted first by get_quote
    std::optional<broker::IBroker::CancelTargetHint> last_cancel_hint;
};

inline broker::BrokerOrderResult result(broker::OrderOutcome st, const std::string& id, const std::string& msg = "",
                                        broker::BrokerErrorCode code = broker::BrokerErrorCode::None,
                                        std::optional<Px> fill = std::nullopt) {
    broker::BrokerOrderResult r;
    r.status = st;
    r.broker_order_id = id;
    r.message = msg;
    r.error_code = code;
    r.fill_price = fill;
    return r;
}

// Script an affirmative synchronous fill. Bare results stay bare for ownership tests.
inline broker::BrokerOrderResult filled_result(const std::string& id, const std::string& symbol, core::Action action,
                                               Shares qty, Px price, std::int64_t placed_ms) {
    auto r = result(broker::OrderOutcome::Filled, id, "成交", broker::BrokerErrorCode::None, price);
    auto& t = r.initial_trade.emplace();
    t.broker_order_id = id;
    t.symbol = symbol;
    t.action = action;
    t.has_action = true;
    t.order_datetime_ms = placed_ms;
    t.order_qty = qty;
    t.filled_qty = qty;
    t.avg_fill_price = price;
    t.status = broker::TradeStatus::Filled;
    return r;
}

// One account: temp ledger + broker + manual clock + captured events.
struct Env {
    TempDir dir;
    core::ManualClock clock;
    market::TwseCalendarRegistry cal;
    storage::AppSettings settings;
    std::unique_ptr<storage::LedgerDb> ledger;
    m3test::MockHttp http;
    std::unique_ptr<feeds::MarketDataProvider> md;  // paper rig only
    std::shared_ptr<broker::IBroker> broker;
    MockBroker* mock{nullptr};
    std::vector<engine::EngineEvent> events;
    std::vector<engine::EngineEvent> notified;
    std::unique_ptr<engine::EngineContext> ctx;
    std::unique_ptr<engine::OrderGateway> gw;

    Env(core::BrokerType account, std::int64_t utc_ms, bool paper) : clock(utc_ms, 1'000'000) {
        settings.broker_type = account;
        ledger = std::make_unique<storage::LedgerDb>(dir.path() / "grid_trader_test.db", account);
        if (paper) {
            const core::Market m = core::market_of(account);
            md = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{m, 60'000, true, true}, http, clock, cal);
            broker = std::make_shared<broker::PaperBroker>(broker::PaperOptions{m, Ratio::from_raw(80'000), {}}, *md, clock, cal);
        } else {
            auto mb = std::make_shared<MockBroker>(account);
            mb->clock = &clock;
            mock = mb.get();
            broker = mb;
        }
        rebuild();
    }
    void rebuild() {
        engine::EngineDeps d;
        d.account = settings.broker_type;
        d.ledger = ledger.get();
        d.broker = broker;
        d.clock = &clock;
        d.calendar = &cal;
        d.calendar_rw = &cal;
        d.settings = [this] { return settings; };
        d.marker_dir = dir.path();
        d.on_event = [this](const engine::EngineEvent& e) { events.push_back(e); };
        d.on_notify = [this](const std::vector<engine::EngineEvent>& v) { notified.insert(notified.end(), v.begin(), v.end()); };
        gw.reset();
        ctx = std::make_unique<engine::EngineContext>(std::move(d));
        ctx->set_recovery_complete(true);
        gw = std::make_unique<engine::OrderGateway>(*ctx);
    }
    void set_cash(Money cash, Money skimmed = Money{}) {
        auto p = ctx->pools();
        p.broker_cash_usd = cash;
        p.skimmed_cash_pool_usd = skimmed;
        ctx->save_pools(p, true);
    }
    [[nodiscard]] bool saw(const std::string& type) const {
        for (const auto& e : events) {
            if (e.type == type) return true;
        }
        return false;
    }
    [[nodiscard]] bool notified_type(const std::string& type) const {
        for (const auto& e : notified) {
            if (e.type == type) return true;
        }
        return false;
    }
};

inline storage::OrderRecord draft(const std::string& sym, core::Action a, std::int64_t qty, const char* limit,
                                  storage::OrderKind kind = storage::OrderKind::Lmt,
                                  storage::TifType tif = storage::TifType::Day) {
    storage::OrderRecord o;
    o.symbol = sym;
    o.action = a;
    o.quantity = Shares::of(qty);
    o.order_type = kind;
    o.tif = tif;
    o.leg_type = storage::LegType::Spot;
    if (limit != nullptr) o.limit_price = px(limit);
    return o;
}

inline engine::SubmitOutcome submit(Env& e, storage::OrderRecord o, engine::OrderOrigin origin = engine::OrderOrigin::Spot) {
    engine::SubmitIntent in;
    in.draft = std::move(o);
    in.origin = origin;
    return e.gw->submit(std::move(in));
}

}  // namespace m4a
