// M3 brokers: PaperBroker US + TW (marketable fills at the quote, resting + touch fills, expiry, TW lot / odd-lot
// rules, fees + tax), IbkrStub, the pure Shioaji parsers (yd unit guard, balance Unfetch, reserve response,
// disposition, cancel response, error classification, CA status) and BrokerFactory account isolation
// (shioaji_tw_live and shioaji_tw_sim run on two different sidecar processes).
#include "doctest_include.hpp"

#include "broker/broker_factory.hpp"
#include "broker/ibkr_stub.hpp"
#include "broker/paper_broker.hpp"
#include "broker/shioaji_tw.hpp"
#include "broker/shioaji_us.hpp"
#include "broker/sidecar_rpc.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "m3_env.hpp"
#include "m3_mock_http.hpp"

using namespace gt;
using namespace gt::broker;

namespace {

core::Px px(const char* s) { return core::parse_px(s).value(); }
core::Money money(const char* s) { return core::parse_money(s).value(); }

BrokerOrderRequest req(const char* sym, core::Action a, std::int64_t qty, const char* limit, core::Market m,
                       TifType tif = TifType::Day, core::OrderType ot = core::OrderType::Lmt) {
    BrokerOrderRequest r;
    r.symbol = core::Symbol(sym);
    r.action = a;
    r.quantity = core::Shares::of(qty);
    r.order_type = ot;
    r.tif = tif;
    if (limit != nullptr) r.limit_price = core::OrderPx::snap(px(limit), m == core::Market::TW ? px("0.01") : px("0.0001"), core::Round::HalfEven).value();
    return r;
}

FeedJson parse(const char* s) { return feeds::parse_feed_json(s); }

struct PaperEnv {
    m3test::MockHttp http;  // every Yahoo request 404s: quotes come from overrides / the catalog
    core::ManualClock clock;
    market::TwseCalendarRegistry cal;
    feeds::MarketDataProvider md;
    PaperBroker broker;
    PaperEnv(core::Market m, std::int64_t utc_ms)
        : clock(utc_ms, 1'000'000), md(feeds::MdpOptions{m, 60'000, true, true}, http, clock, cal),
          broker(PaperOptions{m, core::Ratio::from_raw(80'000), {}}, md, clock, cal) {}
};

std::int64_t ny(const char* d, int h) { return core::from_new_york({core::parse_iso_date(d).value(), {h, 0, 0, 0}}); }
std::int64_t tpe(const char* d, int h) { return core::from_taipei({core::parse_iso_date(d).value(), {h, 0, 0, 0}}); }

}  // namespace

TEST_SUITE("m3.paper") {
    TEST_CASE("US paper: marketable LMT fills at the quote, resting order fills on touch, MKT, cancel, expiry") {
        PaperEnv e(core::Market::US, ny("2026-12-04", 11));
        e.md.set_override("SMH", px("100"));
        auto r = e.broker.place_order(req("SMH", core::Action::Buy, 10, "101", core::Market::US));
        CHECK(r.status == OrderOutcome::Filled);
        CHECK(r.fill_price == px("100"));  // at the quote, not the limit
        CHECK(r.notional == money("1000"));
        CHECK(r.fee == money("0.8"));      // 0.08 %
        CHECK(r.broker_order_id.rfind("PPR-", 0) == 0);
        r = e.broker.place_order(req("SMH", core::Action::Buy, 10, "95", core::Market::US));
        REQUIRE(r.status == OrderOutcome::Submitted);
        CHECK(r.message.find("模擬盤已掛出當日限價單 BUY 10 股 SMH @ $95.00") != std::string::npos);
        CHECK(e.broker.get_order_status(r.broker_order_id)->status == TradeStatus::Submitted);
        e.md.set_override("SMH", px("94"));
        const auto filled = e.broker.get_order_status(r.broker_order_id);
        REQUIRE(filled.has_value());
        CHECK(filled->status == TradeStatus::Filled);
        CHECK(filled->avg_fill_price == px("94"));
        CHECK_FALSE(e.broker.get_order_status(r.broker_order_id).has_value());
        CHECK(e.broker.place_order(req("SMH", core::Action::Sell, 5, nullptr, core::Market::US, TifType::Day, core::OrderType::Mkt)).fill_price == px("94"));
        const auto rest = e.broker.place_order(req("SMH", core::Action::Sell, 1, "200", core::Market::US));
        CHECK(e.broker.cancel_order(rest.broker_order_id).first);
        CHECK(e.broker.get_order_status(rest.broker_order_id)->status == TradeStatus::Cancelled);
        const auto day_old = e.broker.place_order(req("SMH", core::Action::Sell, 1, "200", core::Market::US));
        e.clock.set_utc_ms(ny("2026-12-07", 11));
        const auto expired = e.broker.get_order_status(day_old.broker_order_id);
        REQUIRE(expired.has_value());
        CHECK(expired->status == TradeStatus::Cancelled);
        CHECK(expired->message.find("跨日收盤自動過期") != std::string::npos);
        CHECK(e.broker.place_order(req("SMH", core::Action::Buy, 0, "1", core::Market::US)).status == OrderOutcome::Rejected);
        CHECK(e.broker.get_status().account_id == "PAPER-SINOPAC-H001");
        CHECK(e.broker.get_status().mode_label == "美股紙上模擬 (Paper · 0.08% 費率模擬)");
    }

    TEST_CASE("TW paper: whole + odd lots, tick snapping, IOC / ATC / odd-lot MKT refusals, fees + tax") {
        PaperEnv e(core::Market::TW, tpe("2026-12-04", 10));
        e.md.set_override("2330", px("1000"));
        auto r = e.broker.place_order(req("2330", core::Action::Sell, 1000, "999", core::Market::TW));
        CHECK(r.status == OrderOutcome::Filled);
        CHECK(r.fee == money("3285"));  // commission floor(1e6 * 0.1425% * 0.2) = 285 + 0.3 % tax 3000
        CHECK(r.broker_order_id.rfind("PTW-", 0) == 0);
        r = e.broker.place_order(req("2330", core::Action::Buy, 37, "1003.7", core::Market::TW));  // snapped down to 1000
        CHECK(r.status == OrderOutcome::Filled);
        CHECK(r.fill_price == px("1000"));
        CHECK(r.fee == money("10"));  // floor(37,000 * 0.1425 % * 0.2) = 10 >= NT$1 odd-lot minimum
        CHECK(e.broker.place_order(req("2330", core::Action::Buy, 1500, "1000", core::Market::TW)).message ==
              "台股單筆委託支援 1~999 股或 1,000 股整數倍；目前 1,500 股請分兩筆送出（先 1,000 股，再 500 股）");
        CHECK(e.broker.place_order(req("2330", core::Action::Buy, 10, nullptr, core::Market::TW, TifType::Rod, core::OrderType::Mkt))
                  .message.find("僅支援限價單") != std::string::npos);
        CHECK(e.broker.place_order(req("2330", core::Action::Buy, 1000, "900", core::Market::TW, TifType::Ioc)).message.find("未達立即成交條件") !=
              std::string::npos);
        CHECK(e.broker.place_order(req("2330", core::Action::Buy, 1000, "900", core::Market::TW, TifType::Atc)).status == OrderOutcome::Rejected);
        e.md.set_override("0050", px("195"));
        CHECK(e.broker.place_order(req("0050", core::Action::Sell, 1000, "195", core::Market::TW)).fee == money("250"));  // ETF tax 0.1 %
        CHECK(e.broker.get_status().mode_label == "台股紙上模擬 (Paper TW · 手續費 2 折)");
        CHECK(e.broker.get_status().currency == "TWD");
    }

    TEST_CASE("IBKR stub: never connected, orders refused, no SinoPac maintenance silence") {
        m3test::MockHttp http;
        core::ManualClock clock(ny("2026-12-04", 11), 1);
        market::TwseCalendarRegistry cal;
        feeds::MarketDataProvider md(feeds::MdpOptions{}, http, clock, cal);
        IbkrStubBroker ib(md);
        CHECK(ib.broker_type() == core::BrokerType::Ibkr);
        CHECK_FALSE(ib.get_status().connected);
        CHECK_FALSE(ib.get_status().maintenance_window);
        CHECK_FALSE(ib.applies_sinopac_maintenance_silence());
        CHECK_FALSE(ib.ensure_connected());
        const auto r = ib.place_order(req("SMH", core::Action::Buy, 1, "1", core::Market::US));
        CHECK(r.status == OrderOutcome::Rejected);
        CHECK(r.message == "IBKR 實盤模組將於第二階段（完成開戶與 IB Key 綁定後）啟用");
        CHECK(ib.get_quote("SMH").source == feeds::QuoteSource::Snapshot);
        CHECK_FALSE(ib.reserve_stock("SMH", core::Shares::of(1)).first);
    }
}

TEST_SUITE("m3.shioaji.pure") {
    TEST_CASE("yd_quantity unit guard: Unit.Share yd still in LOTS is distrusted, a scaled yd is trusted") {
        const std::vector<YdRow> share{{"2330", core::Shares::of(2000), core::Shares::of(2)}};
        CHECK(untrusted_yd_symbols(share, std::nullopt) == std::optional<std::set<std::string>>(std::set<std::string>{"2330"}));
        const std::vector<YdRow> common{{"2330", core::Shares::of(2), core::Shares::of(2)}};
        CHECK_FALSE(untrusted_yd_symbols(share, common).has_value());  // lots bug proven: every yd unknown
        const std::vector<YdRow> common_scaled{{"2330", core::Shares::of(2), core::Shares::of(1)}};
        CHECK(untrusted_yd_symbols(share, common_scaled)->empty());
        CHECK(untrusted_yd_symbols({{"2330", core::Shares::of(2000), core::Shares::of(2000)}}, std::nullopt)->empty());
    }

    TEST_CASE("balances: Unfetch / Fetching / errmsg -> nullopt; settlements; USD only for 複委託") {
        const std::int64_t morning = tpe("2026-12-04", 9);
        CHECK_FALSE(parse_tw_balance(parse(R"({"acc_balance":"1000","status":"Unfetch"})"), std::nullopt, morning).has_value());
        CHECK_FALSE(parse_tw_balance(parse(R"({"acc_balance":"1000","status":"AccountBalanceStatus.Fetching"})"), std::nullopt, morning).has_value());
        CHECK_FALSE(parse_tw_balance(parse(R"({"acc_balance":"1000","errmsg":"x"})"), std::nullopt, morning).has_value());
        const auto b = parse_tw_balance(parse(R"({"acc_balance":"1000000.555","status":"Fetched"})"),
                                        parse(R"([{"amount":"-452100","T":1},{"amount":"500","T":0},{"amount":"0","T":2}])"), morning);
        REQUIRE(b.has_value());
        CHECK(b->available_cash == money("1000000.56"));
        CHECK(b->pending_payable == money("452100"));
        CHECK(b->pending_receivable == money("500"));
        CHECK(b->settlement_verified);
        CHECK(parse_tw_balance(parse(R"({"acc_balance":"1"})"), parse(R"([{"amount":"500","T":0}])"), tpe("2026-12-04", 11))->pending_receivable.is_zero());
        CHECK_FALSE(parse_tw_balance(parse(R"({"acc_balance":"1"})"), std::nullopt, morning)->settlement_verified);
        const auto u = parse_us_balance(parse(R"([{"currency":"TWD","balance":"9"},{"currency":"USD","status":"Fetched","available_balance":"25000.5","balance":"26000"}])"),
                                        parse(R"([{"net_amount":"-120.5","currency":"USD"}])"));
        REQUIRE(u.has_value());
        CHECK(u->available_cash == money("25000.5"));
        CHECK(u->total_cash == money("26000"));
        CHECK(u->pending_payable == money("120.5"));
        CHECK_FALSE(parse_us_balance(parse(R"({"currency":"USD","status":"Unfetch","balance":"1"})"), std::nullopt).has_value());
        CHECK_FALSE(parse_us_balance(parse(R"({"currency":"TWD","balance":"1"})"), std::nullopt).has_value());
    }

    TEST_CASE("reserve response, StockInfo disposition, cancel response, place-error classification, CA status") {
        CHECK(parse_reserve_response(parse(R"({"response":{"status":true,"info":"ok"},"error":null})")) == std::make_pair(true, std::string("ok")));
        CHECK(parse_reserve_response(parse(R"({"response":{"status":false,"info":"不足"},"error":null})")).second == "處置股預收券遭拒：不足");
        CHECK(parse_reserve_response(parse(R"({"error":"boom"})")).second == "處置股預收券遭拒：boom");
        CHECK_FALSE(parse_reserve_response(FeedJson()).first);
        const auto d = disposition_from(parse(R"({"disposition_level":"2","disposition_max_lots_single_order":5,"disposition_prepay_ratio":"0"})"));
        CHECK(d.active());
        CHECK_FALSE(d.needs_prepay(core::Shares::of(5000)));
        CHECK(d.needs_prepay(core::Shares::of(5001)));
        CHECK_FALSE(disposition_from(parse(R"({"disposition_level":0})")).active());
        CHECK(inspect_cancel_response(parse(R"({"status":"Cancelled"})")).first == true);
        CHECK(inspect_cancel_response(parse(R"({"status":"Failed","msg":"x"})")).first == false);
        CHECK_FALSE(inspect_cancel_response(parse(R"({"status":"Submitted"})")).first.has_value());
        RpcError timeout;
        timeout.timeout = true;
        CHECK(classify_rpc_place_error(timeout) == PlaceFailure::Ambiguous);
        RpcError unknown;
        unknown.data = parse(R"({"outcome_unknown":true,"exc_mro":["OrderOutcomeUnknownError","ShioajiError"]})");
        CHECK(classify_rpc_place_error(unknown) == PlaceFailure::OutcomeUnknownClass);
        RpcError maint;
        maint.code = -32000;
        maint.data = parse(R"({"outcome_unknown":false,"exc_mro":["SystemMaintenance","ShioajiError"]})");
        CHECK(classify_rpc_place_error(maint) == PlaceFailure::SystemMaintenance);
        RpcError pre;
        pre.code = -32602;
        pre.data = parse(R"({"outcome_unknown":false})");
        CHECK(classify_rpc_place_error(pre) == PlaceFailure::NotSentPreSdk);
        RpcError no_proof;  // no explicit outcome_unknown:false -> never "not sent"
        no_proof.code = -32000;
        CHECK(classify_rpc_place_error(no_proof) == PlaceFailure::Ambiguous);
        const std::int64_t now = tpe("2026-12-04", 9);
        const auto ca = ca_status_fields(now + 20 * core::kMsPerDay + 1000, false, now);
        CHECK(ca.days_left == 20);
        CHECK(ca.warning);
        CHECK_FALSE(ca.expired);
        CHECK(ca_status_fields(now - 1000, false, now).expired);
        CHECK_FALSE(ca_status_fields(now + 40 * core::kMsPerDay, false, now).warning);

        // Regression (2026-12-15 08:30 TW open rush): SDK place timeout covers 10s+ pre-open gateway bursts while
        // staying strictly under kRpcPlaceTimeoutMs < kMutationTimeoutMs (25s), and Unknown outcomes never say "系統將自動重試".
        CHECK(kPlaceSdkTimeoutMs >= 15'000);
        CHECK(kRpcPlaceTimeoutMs > kPlaceSdkTimeoutMs + kPlaceMaxQueueMs);
        CHECK(kRpcPlaceTimeoutMs < 25'000);
        CHECK(core::text::user_facing_broker_error("Timeout Topic: api/v1/order/place_order, Corr: c35, Timeout: 8000ms", false)
                  .find("自動重試") == std::string::npos);
        CHECK(core::text::user_facing_broker_error("ServerError: code: 502, detail: GTRA", false)
                  .find("自動重試") == std::string::npos);
        CHECK(core::text::user_facing_broker_error("Timeout Topic: x", true).find("自動重試") != std::string::npos);

        struct ExposePlaceClassify final : public ShioajiBrokerBase {
            ExposePlaceClassify(ShioajiDeps d, ShioajiCredentials c) : ShioajiBrokerBase(std::move(d), std::move(c), core::Market::TW) {}
            core::BrokerType broker_type() const noexcept override { return core::BrokerType::ShioajiTwLive; }
            BrokerConnectionStatus get_status() override { return {}; }
            feeds::Quote get_quote(const std::string&) override { return {}; }
            feeds::KbarsResult get_kbars_with_source(const std::string&, int, bool, bool, const std::string&) override { return {}; }
            BrokerOrderResult place_order(const BrokerOrderRequest&) override { return {}; }
            std::string account_kind() const override { return "stock"; }
            std::string label() const override { return "永豐台股"; }
            void on_connected(const FeedJson&) override {}
            std::optional<BrokerTradeStatus> parse_trade(const FeedJson&) override { return std::nullopt; }
            BrokerOrderResult call_classify(const RpcError& e, core::Money n) { return classify_place_failure(e, n, label()); }
        };
        core::ManualClock ck(tpe("2026-12-15", 8), 1'000'000);
        market::TwseCalendarRegistry cal;
        m3test::MockHttp http;
        market::QuoteBoard board;
        SessionPool pool;
        feeds::MarketDataProvider md_tw(feeds::MdpOptions{core::Market::TW, 60'000, false, false}, http, ck, cal);
        auto sup = std::make_shared<SidecarSupervisor>(m3test::sim_supervisor(5'000), ck);
        ExposePlaceClassify tw_ex({sup, md_tw, board, ck, cal, pool}, ShioajiCredentials{"K", "S", "", "", "", true});
        timeout.method = "order.place";
        timeout.message = "Timeout Topic: api/v1/order/place_order, Corr: c35, Timeout: 15000ms";
        const auto res_to = tw_ex.call_classify(timeout, money("3078"));
        CHECK(res_to.status == OrderOutcome::Unknown);
        INFO("res_to.message=", res_to.message);
        CHECK(res_to.message.find("自動向券商對帳") != std::string::npos);
        CHECK(res_to.message.find("自動重試") == std::string::npos);
        unknown.message = "OrderOutcomeUnknownError: HTTP 409";
        const auto res_ou = tw_ex.call_classify(unknown, money("3078"));
        CHECK(res_ou.status == OrderOutcome::Unknown);
        CHECK(res_ou.error_code == BrokerErrorCode::OutcomeUnknown);
        CHECK(res_ou.message.find("切勿重複送單") != std::string::npos);
        CHECK(res_ou.message.find("自動重試") == std::string::npos);
    }
}

TEST_SUITE("m3.factory") {
    TEST_CASE("7 accounts: live and sim Shioaji tiers are two different sidecar processes; strict mode matching") {
        m3test::MockHttp http;
        core::SystemClock clock;
        market::TwseCalendarRegistry cal;
        market::QuoteBoard board;
        BrokerFactoryConfig cfg;
        cfg.python = m3test::python();
        cfg.sidecar_script = m3test::real_script();
        cfg.sim_script_override = m3test::fake_script();  // tests: the fake for the SIM tier only
        cfg.watchdog = false;
        auto fp = std::make_unique<BrokerFactory>(cfg, clock, cal, http, board);
        BrokerFactory& f = *fp;
        CHECK(BrokerFactory::tier_of(core::BrokerType::ShioajiTwLive) == SidecarTier::Live);
        CHECK(BrokerFactory::tier_of(core::BrokerType::ShioajiTwSim) == SidecarTier::Sim);
        ShioajiCredentials sim{"KEY", "SECRET", "", "", "", true};
        ShioajiCredentials live{"KEY", "SECRET", "/nonexistent/ca.pfx", "pw", "A123456789", false};
        CHECK_FALSE(f.broker(core::BrokerType::ShioajiTwSim).has_value());  // credentials required
        CHECK_FALSE(f.broker(core::BrokerType::ShioajiTwLive, sim).has_value());  // mode / tier mismatch
        const auto tw_sim = f.broker(core::BrokerType::ShioajiTwSim, sim);
        REQUIRE_MESSAGE(tw_sim.has_value(), (tw_sim ? std::string() : tw_sim.error()));
        const auto tw_live = f.broker(core::BrokerType::ShioajiTwLive, live);  // real sidecar.py, live tier
        REQUIRE_MESSAGE(tw_live.has_value(), (tw_live ? std::string() : tw_live.error()));
        const std::shared_ptr<SidecarSupervisor> s_live = f.supervisor(SidecarTier::Live);
        const std::shared_ptr<SidecarSupervisor> s_sim = f.supervisor(SidecarTier::Sim);
        REQUIRE(s_live != nullptr);
        REQUIRE(s_sim != nullptr);
        CHECK(s_live != s_sim);
        CHECK(s_live->pid() != s_sim->pid());
        CHECK(SidecarProcess::process_alive(s_live->pid()));
        CHECK(SidecarProcess::process_alive(s_sim->pid()));
        CHECK(s_live->hello()["tier"] == "live");
        CHECK(s_live->hello()["sdk"]["name"] == "shioaji");
        CHECK(s_sim->hello()["sdk"]["name"] == "fake-shioaji");
        const auto us_sim = f.broker(core::BrokerType::ShioajiSim, sim);
        REQUIRE(us_sim.has_value());
        CHECK(f.supervisor(SidecarTier::Sim) == s_sim);  // US + TW sim share the sim process
        CHECK((*tw_sim)->connect().connected);
        CHECK((*us_sim)->connect().connected);
        CHECK(f.session_pool(SidecarTier::Sim).refcount(static_cast<ShioajiTWBroker*>(*tw_sim)->session_id()) == 2);
        CHECK((*f.broker(core::BrokerType::Paper))->broker_type() == core::BrokerType::Paper);
        CHECK((*f.broker(core::BrokerType::PaperTw))->market() == core::Market::TW);
        CHECK((*f.broker(core::BrokerType::Ibkr))->broker_type() == core::BrokerType::Ibkr);
        CHECK_THROWS_AS(f.market_data(false, core::Market::US).set_override("SMH", px("1")), std::logic_error);
        CHECK(f.market_data(true, core::Market::US).allow_overrides());
        const std::int64_t live_pid = s_live->pid(), sim_pid = s_sim->pid();
        fp.reset();  // brokers log out, both sidecar trees stop
        CHECK(m3test::wait_for([&] { return !SidecarProcess::process_alive(live_pid) && !SidecarProcess::process_alive(sim_pid); }));
    }
}
