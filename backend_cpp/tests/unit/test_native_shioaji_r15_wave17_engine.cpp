// Wave R17 engine, storage and HTTP regressions. All orders and broker observations are synthetic.
#include "m5fix_orders_support.hpp"
#include "engine/close_out.hpp"
#include "engine/comp_queue.hpp"
#include "engine/working_evidence.hpp"
#include "engine/tentative_price.hpp"
#include "storage/codec_order.hpp"
#include "storage/schema.hpp"
#include "m4c_api_support.hpp"
#include <future>
#include <chrono>
#include "engine/etf/etf_crud.hpp"
#include "engine/etf/etf_trade.hpp"
#include "engine/etf/etf_replay.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_updates.hpp"
#include "engine/pools.hpp"
#include "engine/reconcile.hpp"
#include "engine/review_resolution.hpp"
#include "engine/reverse_fill.hpp"
#include "engine/spot_orders.hpp"
#include "storage/idempotency.hpp"

using namespace gt;
using namespace gt::broker;
using core::Action;
using core::BrokerType;
using core::Money;
using core::OrderStatus;
using core::Shares;
using m4a::money;
using m4a::ny;
using m4a::px;

#include "native_order_book.hpp"

static BrokerTradeStatus official_price(BrokerTradeStatus t, const char* price, bool corroborated = false) {
    t.exact_avg_fill_price = m4a::ratio(price);
    t.price_corroborated = corroborated;
    return t;
}
namespace etf17 = gt::engine::etf;
struct BasketBook : Book {
    std::string basket;
    etf17::TradeRequest buy;
    BasketBook() : Book(BrokerType::ShioajiSim) {
        m4b::set_quote(*this, "NVDA", "100");
        m4b::set_quote(*this, "AMD", "100");
        etf17::CreateEtfRequest create;
        create.ticker = "WAVE";
        create.name = "測試籃子";
        create.constituents = {{"NVDA", m4a::ratio("50"), "", ""}, {"AMD", m4a::ratio("50"), "", ""}};
        basket = etf17::create_custom_etf(*ctx, create).at("id").get<std::string>();
        buy.budget = money("5000");
        buy.idempotency_key = "basket-test-wave17";
    }
    engine::Json trade() { return etf17::trade_custom_etf(*ctx, *gw, basket, buy); }
};

TEST_SUITE("native_shioaji_r15_wave17_engine") {

TEST_CASE("H01 aggregate only LMT bounds before booking or correcting either side") {
    for (auto side : {Action::Buy, Action::Sell}) {
        for (bool prior : {false, true}) {
            Book e;
            const auto o = e.add("bound", 10, "100", OrderStatus::Submitted, side);
            const bool buy = side == Action::Buy;
            if (!buy) {
                storage::ManualPosition p;
                p.symbol = o.symbol;
                p.shares = o.quantity;
                p.avg_cost = px("90");
                p.total_cost_basis = money("900");
                e.ledger->save_manual_position(p, e.ctx->now_iso());
            }
            if (prior) REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 4, "100", true)));
            const auto cash = e.cash();
            const auto before = e.current(o);
            const auto qty = prior ? 4 : 10;
            auto t = e.echo(o, prior ? TradeStatus::PartiallyFilled : TradeStatus::Filled, qty, buy ? "100.01" : "99.99");
            (void)engine::process_single_order_update(*e.ctx, t);
            CHECK(e.current(o).status == OrderStatus::NeedsReview);
            CHECK(e.current(o).filled_quantity == before.filled_quantity);
            CHECK(e.ledger->list_reserved_orders().size() == 1);
            CHECK(e.ledger->get_kv("deals_gross_pending:" + o.id));
            t.avg_fill_price = px("100");
            t.sdk_deal_avg = m4a::ratio(buy ? "100.000001" : "99.999999");
            (void)engine::process_single_order_update(*e.ctx, t);
            CHECK(e.current(o).status == OrderStatus::NeedsReview);
            t.sdk_deal_avg.reset();
            t.exact_avg_fill_price = m4a::ratio(buy ? "100.00000001" : "99.99999999");
            (void)engine::process_single_order_update(*e.ctx, t);
            CHECK(e.cash() == cash);
            CHECK(e.current(o).status == OrderStatus::NeedsReview);
            CHECK(e.ledger->list_order_fills(o.id).size() == (prior ? 1U : 0U));
            (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Filled, 10, "100"), "100"));
            CHECK(e.current(o).status == OrderStatus::Filled);
        }
    }
}

TEST_CASE("H01 implied gross cannot evade the limit with a rounded average") {
    Book e;
    auto o = e.add("implied", 10, "100");
    auto t = e.echo(o, TradeStatus::Filled, 10, "100");
    t.deals_qty = o.quantity;
    t.exact_cum_value = money("1000.0001");
    (void)engine::process_single_order_update(*e.ctx, t);
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.cash() == money("50000"));
    CHECK(e.ledger->list_order_fills(o.id).empty());
}

TEST_CASE("M01 only pre-ledger records can have a filled quantity with no executions") {
    Book e;
    auto o = e.add("missing");
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 10, "100", true)));
    o = e.current(o);
    auto rows = e.ledger->list_order_fills(o.id);
    REQUIRE(rows.size() == 1);
    CHECK_FALSE(e.ledger->record_order_fill(rows.front()));
    e.ledger->delete_order_fills_above(o.id, Shares{});
    storage::apply_ledger_schema(e.ledger->db());
    CHECK_FALSE(engine::booked_fills_match(e.current(o), {}));
    const auto cash = e.cash();
    (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Filled, 10, "99"), "99"));
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.cash() == cash);
    CHECK(e.current(o).tentative_fill_price);
    CHECK_FALSE(e.current(o).fee_manually_verified);
    // Simulate a database created before per-execution rows existed.
    e.ledger->db().exec("DROP TABLE order_fills");
    storage::apply_ledger_schema(e.ledger->db());
    CHECK_FALSE(engine::booked_fills_match(e.current(o), {}));
    auto old = storage::SqliteDb::open_memory();
    old.exec(storage::ledger_ddl());
    old.exec("DROP TABLE order_fills");
    old.exec(R"(INSERT INTO orders(id,symbol,status,notional_usd,data,created_at)
               VALUES('old','NVDA','filled',100,'{"filled_quantity":1}','2020-01-01'))");
    storage::apply_ledger_schema(old);
    auto flag = old.prepare("SELECT json_extract(data,'$.legacy_without_fills') FROM orders");
    REQUIRE(flag.step());
    CHECK(flag.col_int(0) == 1);
    o.legacy_without_fills = true;
    CHECK(engine::booked_fills_match(o, {}));
}

TEST_CASE("L02 ledger durability pragmas agree with the header") {
    Book e;
    auto sync = e.ledger->db().prepare("PRAGMA synchronous");
    REQUIRE(sync.step());
    CHECK(sync.col_int(0) == 2);
    auto checkpoint = e.ledger->db().prepare("PRAGMA wal_autocheckpoint");
    REQUIRE(checkpoint.step());
    CHECK(checkpoint.col_int(0) == 1000);
}

TEST_CASE("M01 synchronous and manual fills fail closed when an insert is ignored") {
    Book e(BrokerType::Paper);
    e.ledger->db().exec("CREATE TRIGGER no_fill BEFORE INSERT ON order_fills BEGIN SELECT RAISE(IGNORE); END");
    e.mock->results.push_back(m4a::result(OrderOutcome::Filled, "sync", "", BrokerErrorCode::None, px("99")));
    const auto done = m4a::submit(e, m4a::draft("NVDA", Action::Buy, 10, "100"));
    REQUIRE(done.kind == engine::SubmitKind::Unknown);
    REQUIRE(done.order.status == OrderStatus::NeedsReview);
    auto req = e.review(done.order);
    req.fill_price = px("99");
    req.idempotency_key = "failed-insert";
    CHECK_THROWS_AS(engine::resolve_review_order(*e.ctx, req), engine::EngineError);
    CHECK(e.current(done.order).status == OrderStatus::NeedsReview);
    CHECK_FALSE(e.ledger->get_manual_position("NVDA"));
    CHECK(e.cash() == money("50000"));
    CHECK_FALSE(storage::get_idempotency_result(*e.ledger, req.idempotency_key));
}

TEST_CASE("M01 a failed execution insertion cannot commit a partial reprice") {
    Book e;
    auto o = e.add("ignored");
    REQUIRE(engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::PartiallyFilled, 1, "100", true)));
    e.ledger->db().exec("CREATE TRIGGER no_fill BEFORE INSERT ON order_fills BEGIN SELECT RAISE(IGNORE); END");
    const auto cash = e.cash();
    (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Filled, 10, "99"), "99"));
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.cash() == cash);
    CHECK(e.current(o).filled_quantity == Shares::of(1));
    CHECK(e.current(o).notional_usd == money("100"));
    CHECK(e.ledger->list_order_fills(o.id).front().fill_price == px("100"));
}

TEST_CASE("H02 fractional and legacy cancellation floors survive restart and never regress") {
    for (const auto text : {"0.5", "1.50000001"}) {
        Book e;
        const auto o = e.add("floor");
        auto& outcome = e.mock->cancel_observation.emplace();
        outcome.dispatch = CancelDispatchState::Dispatched;
        outcome.observed_exact_qty = m4a::ratio(text);
        outcome.has_fractional_observed = true;
        (void)engine::request_cancel_order(*e.ctx, o.id, "測試");
        e.reopen();
        CHECK(engine::cancel_fill_floor(*e.ctx, e.current(o)) == m4a::ratio(text));
        auto lower = e.echo(o, TradeStatus::Cancelled, text[0] == '1' ? 1 : 0, "100");
        (void)engine::process_single_order_update(*e.ctx, lower);
        CHECK(e.current(o).status == OrderStatus::NeedsReview);
        CHECK(e.ledger->list_reserved_orders().size() == 1);
        CHECK_FALSE(e.current(o).filled_quantity.is_positive());
        CHECK(e.cash() == money("50000"));
        auto higher = e.echo(o, TradeStatus::PartiallyFilled, 2, "100");
        higher.has_fractional_fill = true;
        higher.exact_filled_qty = m4a::ratio("2.00000001");
        (void)engine::process_single_order_update(*e.ctx, higher);
        CHECK(engine::cancel_fill_floor(*e.ctx, e.current(o)) == *higher.exact_filled_qty);
        e.ledger->set_kv("cancel_observed_qty:" + o.id, "3", e.ctx->now_iso());
        CHECK(engine::cancel_fill_floor(*e.ctx, e.current(o)) == m4a::ratio("3"));
    }
}

TEST_CASE("H02 missing decimal quantity cannot turn a fractional observation into a zero cancel") {
    Book e;
    const auto o = e.add("unquantified");
    auto& outcome = e.mock->cancel_observation.emplace();
    outcome.dispatch = CancelDispatchState::Dispatched;
    outcome.has_fractional_observed = true;
    (void)engine::request_cancel_order(*e.ctx, o.id, "測試");
    e.reopen();
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Cancelled));
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.ledger->list_reserved_orders().size() == 1);
}

TEST_CASE("H03 equal-quantity conflict holds until the official gross has been applied once") {
    Book e;
    auto o = e.add("conflict");
    REQUIRE(engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Filled, 10, "100"), "100"), Money{}));
    auto t = official_price(e.echo(o, TradeStatus::Filled, 10, "99"), "99");
    t.price_conflict = true;
    (void)engine::process_single_order_update(*e.ctx, t);
    REQUIRE(e.current(o).status == OrderStatus::NeedsReview);
    CHECK(e.current(o).tentative_fill_price);
    CHECK(e.ledger->get_kv("price_conflict:" + o.id));
    const auto cash = e.cash();
    e.reopen();
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Filled, 10));
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    t.price_conflict = false;
    t.price_corroborated = true;
    (void)engine::process_single_order_update(*e.ctx, t, Money{});
    (void)engine::process_single_order_update(*e.ctx, t, Money{});
    CHECK(e.cash() == cash + money("10"));
    CHECK(e.current(o).status == OrderStatus::Filled);
    CHECK_FALSE(e.current(o).tentative_fill_price);
    CHECK_FALSE(e.ledger->get_kv("price_conflict:" + o.id));
    CHECK(e.ledger->list_order_fills(o.id).at(0).notional_usd == money("990"));
}

TEST_CASE("H03 cancel price conflict at the booked quantity cannot be released by an unpriced cancel") {
    Book e;
    const auto o = e.add("cancel-price");
    REQUIRE(engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::PartiallyFilled, 4, "100"), "100")));
    auto& outcome = e.mock->cancel_observation.emplace();
    outcome.dispatch = CancelDispatchState::Dispatched;
    outcome.observed_trade = e.echo(o, TradeStatus::Cancelled, 4, "99");
    outcome.price_conflict = true;
    (void)engine::request_cancel_order(*e.ctx, o.id, "測試");
    CHECK(e.current(o).tentative_fill_price);
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Cancelled, 4));
    CHECK(e.current(o).status == OrderStatus::NeedsReview);
    const auto before = e.cash();
    (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Cancelled, 4, "99"), "99", true));
    CHECK(e.current(o).status == OrderStatus::Cancelled);
    CHECK(e.cash() == before + money("4"));
}

TEST_CASE("H04 M02 fee edit, second price review, bad snapshot, reversal, official price") {
    Book e;
    auto o = e.add("verified");
    const auto provisional = e.echo(o, TradeStatus::Filled, 10, "100", true);
    REQUIRE(engine::process_single_order_update(*e.ctx, provisional));
    e.mock->statuses[o.broker_order_id] = provisional;
    engine::ReviewRequest req;
    req.order_id = o.id;
    req.action = engine::ReviewAction::MarkFilled;
    req.fee_only = true;
    req.fee = money("2.50");
    req.idempotency_key = "verified-fee";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    REQUIRE(e.current(o).fee_manually_verified);
    req.fee_only = false;
    req.fee.reset();
    req.fill_price = px("98");
    req.idempotency_key = "verified-price";
    REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
    const auto good = e.current(o);
    CHECK(good.fee_manually_verified);
    CHECK(good.booked_fee_usd == money("2.50"));
    auto bad = good;
    auto snap = engine::Json::parse(*good.manual_fill_snapshot_json);
    snap["pre_order"]["cum_filled_value_usd"] = 900;
    bad.manual_fill_snapshot_json = snap.dump();
    e.ledger->save_order(bad);
    const auto cash = e.cash();
    CHECK_THROWS_AS(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))), engine::EngineError);
    CHECK(e.cash() == cash);
    e.ledger->save_order(good);
    REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))).at("ok") == true);
    e.reopen();
    CHECK(e.current(o).fee_manually_verified);
    CHECK(e.current(o).tentative_fill_price);
    (void)engine::process_single_order_update(*e.ctx, official_price(e.echo(o, TradeStatus::Filled, 10, "99"), "99"));
    CHECK(e.current(o).booked_fee_usd == money("2.50"));
    CHECK(e.current(o).notional_usd == money("990"));
    CHECK(e.cash() == money("49007.50"));
}

TEST_CASE("H05 M07 HTTP tombstone blocks delayed retry and stale revision before rebooking") {
    m4capi::Rig rig;
    auto& db = rig.srv->context().store.ledger(BrokerType::Paper);
    auto o = m4a::draft("NVDA", Action::Buy, 10, "100");
    o.id = "r17-retry";
    o.broker_order_id = "PPR-retry";
    o.created_at = "2026-12-15T15:00:00Z";
    o.status = OrderStatus::NeedsReview;
    db.save_order(o);
    const std::string path = "/api/orders/" + o.id;
    engine::Json req{{"action", "mark_filled"}, {"fill_price", 99}, {"fee_usd", 1}, {"idempotency_key", "old-http-review"}};
    REQUIRE(rig.post(path + "/resolve-review", req).status == 200);
    const auto rev = engine::review_revision(*db.get_order_by_id(o.id));
    REQUIRE(rig.post(path + "/reverse-manual-fill", engine::Json{{"expected_revision", rev}}).status == 200);
    const auto retry = rig.post(path + "/resolve-review", req);
    CHECK(retry.status == 409);
    CHECK(retry.detail().find("本機") != std::string::npos);
    CHECK(retry.detail().find("沖銷") != std::string::npos);
    CHECK_FALSE(db.get_manual_position(o.symbol));
    CHECK(db.list_order_fills(o.id).empty());
    req["idempotency_key"] = "new-http-review";
    req["expected_revision"] = rev;
    CHECK(rig.post(path + "/resolve-review", req).status == 409);
    const auto listing = rig.call("GET", "/api/orders");
    REQUIRE(listing.status == 200);
    REQUIRE(listing.json.at(0).at("id") == o.id);
    req["expected_revision"] = listing.json.at(0).at("review_revision");
    const auto fresh = rig.post(path + "/resolve-review", req);
    INFO(fresh.detail());
    REQUIRE(fresh.status == 200);
    REQUIRE(db.get_manual_position(o.symbol));
    CHECK(db.get_manual_position(o.symbol)->shares == o.quantity);
    const auto corrected = rig.call("GET", "/api/orders").json.at(0);
    CHECK(corrected.at("fee_manually_verified") == true);
    CHECK(corrected.at("review_revision") != rev);
    const auto old = rig.post(path + "/reverse", engine::Json{{"expected_revision", rev}});
    CHECK(old.status == 409);
    CHECK(old.header("x-idempotency-state").empty());
    CHECK(db.get_manual_position(o.symbol)->shares == o.quantity);
    CHECK(db.list_order_fills(o.id).size() == 1);
    CHECK(rig.post(path + "/reverse", engine::Json{{"expected_revision", corrected.at("review_revision")}}).status == 200);
    CHECK_FALSE(db.get_manual_position(o.symbol));
    const auto slot = rig.srv->context().writes.acquire(BrokerType::Paper, std::string("busy-review"));
    req["idempotency_key"] = "busy-review";
    const auto busy = rig.post(path + "/resolve-review", req);
    CHECK(busy.status == 409);
    CHECK(busy.header("x-idempotency-state") == "processing");
}

TEST_CASE("H06 TW explicit IOC and FOK never become resting orders") {
    for (const auto tif : {storage::TifType::Ioc, storage::TifType::Fok}) {
        m4a::Env e(BrokerType::ShioajiTwSim, m4a::tpe("2026-12-08", 10), false);
        e.set_cash(money("10000000"));
        m4b::set_quote(e, "2330", "1000");
        e.mock->limits = {px("900"), px("1100")};
        engine::ManualOrderRequest r;
        r.symbol = "2330";
        r.action = Action::Buy;
        r.tif = tif;
        r.order_type = storage::OrderKind::Mkt;
        for (int qty : {1, 1001}) {
            r.quantity = Shares::of(qty);
            CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, r), engine::EngineError);
        }
        r.quantity = Shares::of(1000);
        e.clock.set_utc_ms(m4a::tpe("2026-12-08", 13, 27));
        REQUIRE(e.ctx->session().is_closing_auction);
        CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, r), engine::EngineError);
        CHECK(e.mock->place_calls == 0);
        e.clock.set_utc_ms(m4a::tpe("2026-12-08", 10));
        r.order_type = storage::OrderKind::Lmt;
        r.limit_price = px("950");
        (void)engine::place_spot_order(*e.ctx, *e.gw, r);
        REQUIRE(e.mock->place_calls == 1);
        CHECK(e.mock->placed.front().tif == tif);
        r.order_type = storage::OrderKind::Mkt;
        r.limit_price.reset();
        (void)engine::place_spot_order(*e.ctx, *e.gw, r);
        REQUIRE(e.mock->place_calls == 2);
        CHECK(e.mock->placed.back().tif == tif);
        CHECK(e.mock->placed.back().order_type == core::OrderType::Mkt);
        r.quantity = Shares::of(3);
        r.tif = storage::TifType::Rod;
        (void)engine::place_spot_order(*e.ctx, *e.gw, r);
        REQUIRE(e.mock->place_calls == 3);
        CHECK(e.mock->placed.back().tif == storage::TifType::Rod);
        CHECK(e.mock->placed.back().order_type == core::OrderType::Lmt);
    }
}

TEST_CASE("H06 a queued immediate order cannot rest after a gap trims it to odd lots") {
    for (const auto tif : {storage::TifType::Ioc, storage::TifType::Fok}) {
        m4a::Env e(core::BrokerType::ShioajiTwLive, m4a::tpe("2026-12-08", 8, 40), false);
        e.set_cash(money("105000"));
        e.mock->live_balance_check = true;
        e.mock->balance = broker::BrokerAccountBalance{};
        e.mock->balance->currency = "TWD";
        e.mock->balance->available_cash = money("105000");
        e.mock->balance->total_cash = money("105000");
        e.mock->balance->settlement_verified = true;
        e.mock->limits = {px("90"), px("110")};
        e.mock->refs["2317"] = px("100");
        m4b::set_quote(e, "2317", "100", false);
        engine::ManualOrderRequest req;
        req.symbol = "2317";
        req.action = Action::Buy;
        req.quantity = Shares::of(1000);
        req.order_type = storage::OrderKind::Mkt;
        req.tif = tif;
        req.idempotency_key = "cpp-tw-preopen-mkt-1";
        const auto qres = engine::place_spot_order(*e.ctx, *e.gw, req);
        CHECK(qres["queued"] == true);
        CHECK(qres["wait_code"] == "preopen_wait");
        CHECK(qres["compensation"]["cap_mode"] == "best_open");
        const std::string cid = qres["compensation"]["id"].get<std::string>();
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->placed.empty());
        e.clock.set_utc_ms(m4a::tpe("2026-12-08", 9, 5));
        m4b::set_quote(e, "2317", "107", true);
        e.mock->best_bid_asks["2317"] = broker::BestBidAsk{px("106.5"), px("108"), std::int64_t{2000}};
        engine::process_compensation_queue(*e.ctx, *e.gw);
        CHECK(e.mock->placed.empty());
        REQUIRE(e.ledger->get_compensation_order(cid));
        CHECK(e.ledger->get_compensation_order(cid)->status == core::CompStatus::Failed);
    }
}

TEST_CASE("H07 no pending, unknown or conflicting report is proof of working at close") {
    for (int mode = 0; mode < 11; ++mode) {
        CAPTURE(mode);
        m4a::Env e(BrokerType::ShioajiTwLive, m4a::tpe("2026-12-08", 13, 29), false);
        const auto o = m5fix_orders::working_order(e, "pending", e.clock.now_utc_ms());
        e.mock->set_status(o.broker_order_id, TradeStatus::Submitted, 1000, 0, {}, o.symbol);
        auto& t = e.mock->statuses.at(o.broker_order_id);
        if (mode == 0) t.status_detail = "pending_submit";
        if (mode == 1) t.status_detail = "inactive_pending";
        if (mode == 2) t.status = TradeStatus::Unknown;
        if (mode == 3) t.unproven_working = true;
        if (mode == 4) t.deal_conflict = true;
        if (mode == 5) t.identity_conflict = true;
        if (mode == 6) t.has_fractional_fill = true;
        if (mode == 7) t.price_conflict = true;
        if (mode == 8) t.unverified_cancel = true;
        if (mode == 9) t.cancel_evidence_conflict = true;
        if (mode == 10) t.price_conflict = t.identity_conflict = true;
        CHECK_FALSE(engine::is_affirmatively_working_trade(t));
        (void)engine::sync_broker_orders(*e.ctx, true);
        CHECK_FALSE(m5fix_orders::seen_stamp(e, o.id));
        if (mode == 10) CHECK(e.ledger->get_order_by_id(o.id).value().tentative_fill_price);
        e.clock.set_utc_ms(m4a::tpe("2026-12-08", 18));
        (void)engine::run_session_closeout(*e.ctx);
        CHECK(e.ledger->get_order_by_id(o.id)->status == OrderStatus::NeedsReview);
        CHECK_FALSE(m5fix_orders::day1_row(e, o));
        CHECK(e.ledger->list_reserved_orders().size() == 1);
    }
}

TEST_CASE("H08 M04 half-even split, cumulative skim clawback and remaining gross") {
    Book e;
    storage::BotConfig bot;
    bot.id = "half-even";
    bot.symbol = bot.name = "NVDA";
    bot.budget_usd = money("1000");
    bot.total_shares = Shares::of(2);
    bot.total_cost_basis = bot.pure_cost.emplace(money("5.35"));
    bot.avg_cost = px("2.68");
    bot.auto_reset_cycle = false;
    bot.skim_ratio_pct = m4a::ratio("50");
    e.ledger->save_bot(bot, e.ctx->now_iso());
    auto o = e.add("sell", 2, "1", OrderStatus::Submitted, Action::Sell, bot.id);
    auto t = official_price(e.echo(o, TradeStatus::PartiallyFilled, 1, "4.68"), "4.68");
    REQUIRE(engine::process_single_order_update(*e.ctx, t, Money{}));
    CHECK(e.current(o).booked_realized_profit_usd == money("2"));
    CHECK(e.current(o).booked_skimmed_profit_usd == money("1"));
    CHECK(e.ledger->get_bot(bot.id)->pure_cost == money("2.67"));
    CHECK(e.ledger->get_bot(bot.id)->total_cost_basis == money("2.67"));
    t = official_price(e.echo(o, TradeStatus::Filled, 2, "3.175"), "3.175");
    REQUIRE(engine::process_single_order_update(*e.ctx, t, Money{}));
    CHECK(e.current(o).booked_realized_profit_usd == money("1"));
    CHECK(e.current(o).booked_skimmed_profit_usd == money("0.50"));
    CHECK(e.ctx->pools().skimmed_cash_pool_usd == money("0.50"));
    CHECK(e.cash() == money("50005.85"));
}

TEST_CASE("M03 M05 reverse excess shares and signed proceeds independently of owned shares") {
    for (bool spot : {false, true}) {
        CAPTURE(spot);
        Book e(BrokerType::Paper);
        storage::BotConfig bot;
        bot.id = "overfill";
        bot.name = bot.symbol = "NVDA";
        bot.budget_usd = money("1000");
        bot.total_shares = Shares::of(1);
        bot.avg_cost = px("1");
        bot.total_cost_basis = money("1");
        bot.auto_reset_cycle = false;
        if (spot) {
            storage::ManualPosition p;
            p.symbol = "NVDA";
            p.shares = bot.total_shares;
            p.avg_cost = bot.avg_cost;
            p.total_cost_basis = bot.total_cost_basis;
            e.ledger->save_manual_position(p, e.ctx->now_iso());
        } else e.ledger->save_bot(bot, e.ctx->now_iso());
        const auto o = e.add("sell", 2, "1", OrderStatus::NeedsReview, Action::Sell, spot ? "" : bot.id);
        auto req = e.review(o);
        req.fill_price = px("1");
        req.fee = money("4");
        req.idempotency_key = "manual-overfill";
        const auto cash = e.cash();
        REQUIRE(engine::resolve_review_order(*e.ctx, req).at("ok") == true);
        CHECK(e.cash() == cash - money("2"));
        REQUIRE(engine::reverse_manual_fill(*e.ctx, o.id, "", engine::review_revision(*e.ctx->db().get_order_by_id(o.id))).at("ok") == true);
        CHECK(e.cash() == cash);
        CHECK(e.ledger->list_order_fills(o.id).empty());
        if (spot) {
            CHECK(e.ledger->get_manual_position(o.symbol)->shares == Shares::of(1));
            CHECK(e.ledger->total_manual_realized_pnl().is_zero());
        } else CHECK(e.ledger->get_bot(bot.id)->total_shares == Shares::of(1));
        Money net;
        for (const auto& cf : e.ledger->list_ledger()) net += cf.gross_proceeds_usd - cf.fee_usd;
        CHECK(net.is_zero());
    }
}

TEST_CASE("M06 every reserved status and tentative terminal survives capped order history") {
    m4capi::Rig rig;
    auto& db = rig.srv->context().store.ledger(BrokerType::Paper);
    int i = 0;
    db.atomic([&] {
        auto o = m4a::draft("NVDA", Action::Buy, 10, "100");
        o.created_at = "2026-12-01T13:00:00Z";
        for (auto st : {OrderStatus::Submitted, OrderStatus::PartiallyFilled, OrderStatus::NeedsReview,
                        OrderStatus::PendingSubmit, OrderStatus::CancelPending, OrderStatus::Unknown, OrderStatus::Filled}) {
            o.id = "old-" + std::to_string(++i);
            o.status = st;
            o.tentative_fill_price = st == OrderStatus::Filled;
            db.save_order(o);
        }
        o.tentative_fill_price = false;
        o.created_at = "2026-12-15T13:00:00Z";
        for (int j = 0; j < 205; ++j) {
            o.id = "new-" + std::to_string(j);
            db.save_order(o);
        }
    });
    const auto response = rig.call("GET", "/api/orders");
    CHECK(response.status == 200);
    CHECK(response.json.size() == 207);
    CHECK(db.list_orders_safe().valid.size() == 207);
}

TEST_CASE("M07 local review timeout cannot imply exchange submission") {
    m4capi::Rig rig;
    rig.srv->write_guard().set_default_timeout_ms(200);
    std::promise<void> gate;
    const auto opened = gate.get_future().share();
    rig.srv->manager().actor(BrokerType::Paper).post_async([opened](engine::EngineContext&, engine::OrderGateway&) {
        (void)opened.wait_for(std::chrono::seconds(5));
    });
    const auto r = rig.post("/api/orders/slow/resolve-review", {{"action", "mark_filled"}, {"fill_price", 99}},
                            "paper", m4capi::idem("local-review-timeout"));
    gate.set_value();
    REQUIRE(r.status == 504);
    CHECK(r.header("x-order-outcome").empty());
    CHECK(r.detail().find("本機帳務") != std::string::npos);
    CHECK(r.detail().find("可能已送出") == std::string::npos);
    CHECK(r.detail().find("未向券商送單") != std::string::npos);
}

TEST_CASE("M08 partial spot receipt separates booked gross, fee and pending estimate") {
    Book e(BrokerType::ShioajiSim);
    m4b::set_quote(e, "NVDA", "100");
    auto result = m4a::result(OrderOutcome::Submitted, "partial");
    auto draft = m4a::draft("NVDA", Action::Buy, 10, "100");
    draft.broker_order_id = result.broker_order_id;
    result.initial_trade = e.echo(draft, TradeStatus::PartiallyFilled, 2, "99");
    e.mock->results.push_back(result);
    engine::ManualOrderRequest r;
    r.action = Action::Buy;
    r.symbol = draft.symbol;
    r.quantity = draft.quantity;
    r.limit_price = draft.limit_price;
    const auto receipt = engine::place_spot_order(*e.ctx, *e.gw, r);
    const auto note = receipt.at("order").at("note").get<std::string>();
    CHECK(note.find("198.00") != std::string::npos);
    CHECK(note.find("已入帳費用") != std::string::npos);
    CHECK(note.find("剩餘 8 股預估交割") != std::string::npos);
    CHECK(note.find("實扣") == std::string::npos);
}

TEST_CASE("M09 failed broker sync supersedes a prior matched dashboard") {
    m4capi::Rig rig;
    auto& ctx = rig.srv->context();
    (void)ctx.read(BrokerType::ShioajiSim, [](engine::EngineContext& e, engine::OrderGateway&) {
        e.runtime().last_reconciliation = engine::Json{{"status", "matched"}, {"positions_verified", true}};
        e.set_recovery_complete(false);
        e.touch();
        return engine::Json::object();
    });
    const auto sync = rig.post("/api/broker/sync", engine::Json::object(), "shioaji_sim");
    REQUIRE(sync.status == 200);
    const auto dash = rig.call("GET", "/api/dashboard", "", "shioaji_sim");
    REQUIRE(dash.status == 200);
    const auto& rec = dash.json.at("reconciliation");
    CHECK(rec.at("positions_verified") == false);
    CHECK(rec.at("status") != "matched");
    CHECK(rec.at("status") == sync.json.at("reconciliation").at("status"));
}

TEST_CASE("M10 initial PendingSubmit cannot authorize another leg") {
    BasketBook e;
    e.mock->on_place = [&](const BrokerOrderRequest& r) {
        if (e.mock->place_calls != 1) return;
        auto result = m4a::result(OrderOutcome::Submitted, "pending");
        auto& t = result.initial_trade.emplace();
        t.broker_order_id = result.broker_order_id;
        t.symbol = r.symbol.value();
        t.action = r.action;
        t.has_action = true;
        t.order_qty = r.quantity;
        t.order_datetime_ms = e.clock.now_utc_ms();
        t.status = TradeStatus::Submitted;
        t.status_detail = "pending_submit";
        e.mock->results.push_back(result);
    };
    REQUIRE(e.trade().at("skipped_count") == 1);
    e.reopen();
    CHECK(etf17::resume_pending_baskets(*e.ctx, *e.gw) == 0);
    CHECK(e.mock->place_calls == 1);
    auto o = e.ledger->get_order_by_broker_id("pending").value();
    (void)engine::process_single_order_update(*e.ctx, e.echo(o, TradeStatus::Submitted));
    CHECK(etf17::resume_pending_baskets(*e.ctx, *e.gw) == 1);
    CHECK(e.mock->place_calls == 2);
}

TEST_CASE("M10 durable basket resumes an unattempted sibling once after affirmative working evidence") {
    for (auto status : {TradeStatus::Submitted, TradeStatus::PartiallyFilled}) {
        BasketBook e;
        e.mock->results.push_back(m4a::result(OrderOutcome::Unknown, "waiting"));
        REQUIRE(e.trade().at("skipped_count") == 1);
        const auto o = e.ledger->get_order_by_broker_id("waiting").value();
        auto pending = e.echo(o, TradeStatus::Submitted);
        pending.status_detail = "pending_submit";
        (void)engine::process_single_order_update(*e.ctx, pending);
        CHECK(etf17::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        const auto working = status == TradeStatus::Submitted ? e.echo(o, status) : e.echo(o, status, 1, "100");
        (void)engine::process_single_order_update(*e.ctx, working);
        e.reopen();
        e.set_cash(money("1"));
        CHECK(etf17::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        e.set_cash(money("50000"));
        CHECK(etf17::resume_pending_baskets(*e.ctx, *e.gw) == 1);
        CHECK(etf17::resume_pending_baskets(*e.ctx, *e.gw) == 0);
        REQUIRE(e.mock->place_calls == 2);
        CHECK(e.mock->placed[0].symbol.value() != e.mock->placed[1].symbol.value());
    }
}

}  // TEST_SUITE
