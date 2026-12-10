// M4-A trading spine scenarios against real temp SQLite ledgers + PaperBroker + a fault-injecting IBroker:
// kill latch / DB kill switch / marker, the anti-default cash gate (never on a SELL), the durable PendingSubmit
// pre-write, outcome-unknown locking vs definite rejection + back-off, TW / US order guards (2026/12/07 odd-lot
// reform, closing auction, band, tick, lot), spot orders (TW split + idempotency + queued intent trigger) and the
// AccountActor strand with concurrent lock-free snapshot readers.
#include "m4a_support.hpp"

#include "engine/account_actor.hpp"
#include "engine/cash_gate.hpp"
#include "engine/order_cancel.hpp"
#include "engine/order_sync.hpp"
#include "engine/reservations.hpp"
#include "engine/spot_orders.hpp"
#include "storage/kill_marker.hpp"

#include <asio/io_context.hpp>
#include <thread>

using namespace m4a;
using engine::BlockCode;
using engine::SubmitKind;
using core::Action;
using core::OrderStatus;

namespace {

void add_manual(Env& e, const char* sym, std::int64_t shares, const char* avg) {
    storage::ManualPosition p;
    p.symbol = sym;
    p.shares = Shares::of(shares);
    p.avg_cost = px(avg);
    p.total_cost_basis = core::notional(px(avg), Shares::of(shares));
    e.ledger->save_manual_position(p, e.ctx->now_iso());
}

broker::BrokerAccountBalance usd_balance(const char* avail, const char* total, const char* pending = "0") {
    broker::BrokerAccountBalance b;
    b.currency = "USD";
    b.available_cash = money(avail);
    b.total_cash = money(total);
    b.pending_settlement = money(pending);
    b.pending_payable = money(pending).is_negative() ? -money(pending) : Money{};
    b.settlement_verified = true;
    return b;
}

}  // namespace

TEST_SUITE("m4a.spine") {
    TEST_CASE("kill latch + DB kill switch block every BUY and SELL; unlock restores; marker survives a restart") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("10000"));
        add_manual(e, "SMH", 50, "90");
        const auto ks = engine::engage_kill_switch(*e.ctx, "測試急停");
        CHECK(ks["persisted"] == true);
        CHECK(e.ledger->kill_switch_flag());
        CHECK(e.notified_type("kill_switch_engaged"));
        auto b = submit(e, draft("SMH", Action::Buy, 10, "101"));
        CHECK(b.kind == SubmitKind::Blocked);
        CHECK(b.block_code == BlockCode::KillSwitch);
        auto s = submit(e, draft("SMH", Action::Sell, 10, "99"));
        CHECK(s.block_code == BlockCode::KillSwitch);
        CHECK(e.ledger->list_orders(10).empty());  // nothing was even pre-written
        engine::unlock_kill_switch(*e.ctx);
        CHECK_FALSE(e.ledger->kill_switch_flag());
        b = submit(e, draft("SMH", Action::Buy, 10, "101"));
        CHECK(b.kind == SubmitKind::Filled);
        // the persisted DB flag alone (no latch) and the settings flag alone both block
        e.ledger->set_kill_switch_only(true, e.ctx->now_iso());
        CHECK(submit(e, draft("SMH", Action::Sell, 1, "99")).block_code == BlockCode::KillSwitch);
        e.ledger->set_kill_switch_only(false, e.ctx->now_iso());
        e.settings.kill_switch = true;
        CHECK(submit(e, draft("SMH", Action::Sell, 1, "99")).block_code == BlockCode::KillSwitch);
        e.settings.kill_switch = false;
        // SQLite unwritable fallback: the marker re-engages the latch on the next start
        REQUIRE(storage::write_kill_marker(e.dir.path(), core::BrokerType::Paper, e.ctx->now_iso()));
        e.rebuild();
        CHECK_FALSE(e.ctx->kill().latched());
        CHECK(e.ctx->kill().restore_from_marker());
        CHECK(e.ctx->kill().latched());
        CHECK(e.ledger->kill_switch_flag());
        CHECK_FALSE(storage::kill_marker_present(e.dir.path(), core::BrokerType::Paper));  // migrated into SQLite
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "101")).block_code == BlockCode::KillSwitch);
        e.ctx->kill().release();
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "101")).kind == SubmitKind::Filled);
    }

    TEST_CASE("paper cash gate blocks oversized buys with exact wording; a SELL is never cash-gated") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("1000"));
        auto b = submit(e, draft("SMH", Action::Buy, 20, "100"));
        CHECK(b.block_code == BlockCode::InsufficientCash);
        CHECK(b.message.find("模擬交割戶自由可用美元不足（需 $2,001.60") != std::string::npos);
        CHECK(b.message.find("NT$") == std::string::npos);  // Phase 20: never TW wording on a US account
        CHECK(e.notified_type("buy_blocked_insufficient_cash"));
        CHECK(e.ledger->list_orders(10).empty());
        e.set_cash(Money{});
        add_manual(e, "SMH", 50, "90");
        const auto s = submit(e, draft("SMH", Action::Sell, 10, "99"));
        REQUIRE(s.kind == SubmitKind::Filled);  // zero cash: the exit still goes out
        CHECK(e.ctx->pools().broker_cash_usd == money("999.19"));  // 1000 - 0.80 commission - 0.01 TAF
        CHECK(e.ledger->get_manual_position("SMH")->shares == Shares::of(40));
        // reservations: a resting BUY locks cash, a second one beyond it is refused
        e.set_cash(money("1000"));
        CHECK(submit(e, draft("SMH", Action::Buy, 9, "95")).kind == SubmitKind::Submitted);  // rests (quote 100)
        CHECK(engine::buy_reservations(*e.ctx, e.settings).all == money("855.68"));
        CHECK(submit(e, draft("SMH", Action::Buy, 2, "95")).block_code == BlockCode::InsufficientCash);
    }

    TEST_CASE("live cash gate: min(local, broker available, broker total) minus T+1 payables; SELL never consults it") {
        Env e(core::BrokerType::ShioajiLive, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.mock->live_balance_check = true;
        e.set_cash(money("5000"));
        e.mock->balance = usd_balance("8000", "8000", "-3000");  // 3,000 still owed at T+1
        auto b = submit(e, draft("SMH", Action::Buy, 60, "100"));
        CHECK(b.block_code == BlockCode::InsufficientCash);
        CHECK(b.message.find("未交割應付 -$3,000.00") != std::string::npos);
        CHECK(submit(e, draft("SMH", Action::Buy, 40, "100")).kind == SubmitKind::Submitted);
        // the broker's available cash binds even when the local ledger has more
        e.ctx->balance() = {};
        e.mock->balance = usd_balance("1500", "5000");
        auto c = submit(e, draft("SMH", Action::Buy, 20, "50"));
        CHECK(c.block_code == BlockCode::InsufficientCash);
        // unverified settlements fail CLOSED in strict mode
        e.ctx->balance() = {};
        auto unv = usd_balance("9000", "9000");
        unv.settlement_verified = false;
        e.mock->balance = unv;
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "100")).block_code == BlockCode::BalanceUnavailable);
        // a SELL: no balance call at all, never blocked by cash
        add_manual(e, "SMH", 10, "80");
        e.set_cash(Money{});
        const auto calls = e.mock->balance_calls;
        CHECK(submit(e, draft("SMH", Action::Sell, 10, "100")).kind == SubmitKind::Submitted);
        CHECK(e.mock->balance_calls == calls);
        // material deficit hard lock
        e.ctx->balance() = {};
        e.set_cash(money("10000"));
        e.mock->balance = usd_balance("100", "100");
        e.ctx->last_cash_report() = {};
        auto d = submit(e, draft("SMH", Action::Buy, 1, "100"));
        CHECK(d.block_code == BlockCode::CashMismatch);
    }

    TEST_CASE("PendingSubmit is durable in SQLite BEFORE place_order; definite reject releases + backs off") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("100000"));
        bool seen_pending = false;
        e.mock->on_place = [&](const broker::BrokerOrderRequest&) {
            storage::LedgerDb other(e.ledger->path(), core::BrokerType::ShioajiSim, storage::OpenMode::ReadOnly);
            const auto row = other.get_order_by_id("ord-prewrite");  // a SECOND connection sees the committed row
            seen_pending = row && row->status == OrderStatus::PendingSubmit;
        };
        auto o = draft("SMH", Action::Buy, 10, "100");
        o.id = "ord-prewrite";
        CHECK(submit(e, o).kind == SubmitKind::Submitted);
        CHECK(seen_pending);
        e.mock->on_place = nullptr;
        // definite refusal: Rejected atomically, reservation released, back-off recorded
        e.mock->results.push_back(result(broker::OrderOutcome::Rejected, "", "unexplained broker refusal"));
        const auto rj = submit(e, draft("SMH", Action::Buy, 5, "99"), engine::OrderOrigin::Compensation);
        CHECK(rj.kind == SubmitKind::Rejected);
        CHECK(rj.order.status == OrderStatus::Rejected);
        CHECK(rj.order.broker_order_id.rfind("REJ-", 0) == 0);
        CHECK(e.ledger->get_order_by_id(rj.order.id)->status == OrderStatus::Rejected);
        const Money reserved = engine::buy_reservations(*e.ctx, e.settings).all;
        CHECK(reserved == money("1000.80"));  // only the first (submitted) order stays reserved
        const auto calls = e.mock->place_calls;
        CHECK(submit(e, draft("SMH", Action::Buy, 5, "99"), engine::OrderOrigin::Compensation).block_code == BlockCode::RejectBackoff);
        CHECK(e.mock->place_calls == calls);  // the broker is not spammed
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "99")).kind == SubmitKind::Submitted);  // a user retry may go
        e.clock.advance_ms(31'000);
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "99"), engine::OrderOrigin::Compensation).kind == SubmitKind::Submitted);
        // account-wide rate limit blocks the user too
        e.mock->results.push_back(result(broker::OrderOutcome::Rejected, "", "too many", broker::BrokerErrorCode::RateLimited));
        CHECK(submit(e, draft("SMH", Action::Sell, 1, "100")).block_code == BlockCode::InsufficientShares);
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "98")).kind == SubmitKind::Rejected);
        CHECK(submit(e, draft("SMH", Action::Buy, 1, "98")).block_code == BlockCode::RejectBackoff);
    }

    TEST_CASE("outcome unknown locks the order + reservation and is NEVER retried blindly") {
        Env e(core::BrokerType::ShioajiSim, ny("2026-12-07", 11), false);
        e.mock->quotes["SMH"] = px("100");
        e.set_cash(money("100000"));
        e.mock->results.push_back(result(broker::OrderOutcome::Unknown, "", "timeout", broker::BrokerErrorCode::OutcomeUnknown));
        auto u = submit(e, draft("SMH", Action::Buy, 10, "100"));
        CHECK(u.kind == SubmitKind::Unknown);
        CHECK(e.ledger->get_order_by_id(u.order.id)->status == OrderStatus::Unknown);
        CHECK(engine::buy_reservations(*e.ctx, e.settings).unconfirmed == money("1000.80"));
        CHECK(e.notified_type("order_unknown"));
        e.mock->throw_on_place = true;  // transport loss inside place_order
        auto t = submit(e, draft("SMH", Action::Buy, 3, "100"));
        CHECK(t.kind == SubmitKind::Unknown);
        e.mock->throw_on_place = false;
        e.mock->results.push_back(result(broker::OrderOutcome::Submitted, "", "accepted but no id"));
        CHECK(submit(e, draft("SMH", Action::Buy, 2, "100")).kind == SubmitKind::Unknown);
        const auto calls = e.mock->place_calls;
        (void)engine::sync_broker_orders(*e.ctx);
        CHECK(e.mock->place_calls == calls);  // sync never re-sends
        CHECK(e.ledger->list_open_orders().size() == 3);
    }

    TEST_CASE("TW guards: lot / tick / band / ATC, 08:30 odd-lot reform, 13:25 closing auction row, off-hours") {
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 10), false);
        e.mock->quotes["2330"] = px("1000");
        e.set_cash(money("10000000"));
        CHECK(submit(e, draft("2330", Action::Buy, 300, "1000", storage::OrderKind::Lmt, storage::TifType::Ioc)).block_code ==
              BlockCode::InvalidOrder);
        CHECK(submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Atc)).block_code ==
              BlockCode::InvalidOrder);
        const auto lot = submit(e, draft("2330", Action::Buy, 1500, "1000"));
        CHECK(lot.block_code == BlockCode::InvalidOrder);
        CHECK(lot.message.find("1,500") != std::string::npos);
        CHECK(submit(e, draft("2330", Action::Buy, 1000, "1003")).block_code == BlockCode::InvalidOrder);  // tick 5
        e.mock->limits = {px("900"), px("1100")};
        const auto band = submit(e, draft("2330", Action::Buy, 1000, "1105"));
        CHECK(band.block_code == BlockCode::PriceBand);
        CHECK(band.message.find("NT$") != std::string::npos);
        CHECK(e.mock->place_calls == 0);
        // pre-open call auction: odd + whole ROD limit orders accepted from 08:30, a market order waits
        e.clock.set_utc_ms(tpe("2026-12-07", 8, 35));
        CHECK(submit(e, draft("2330", Action::Buy, 300, "1000", storage::OrderKind::Lmt, storage::TifType::Rod)).kind == SubmitKind::Submitted);
        CHECK(submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod)).kind == SubmitKind::Submitted);
        CHECK(submit(e, draft("2330", Action::Buy, 1000, nullptr, storage::OrderKind::Mkt, storage::TifType::Rod)).block_code ==
              BlockCode::MarketClosed);
        // 13:25-13:30 closing auction: MKT refused at Python's exact point -> a `rejected` row, broker never called
        e.clock.set_utc_ms(tpe("2026-12-07", 13, 27));
        const auto calls = e.mock->place_calls;
        const auto ca = submit(e, draft("2330", Action::Sell, 1000, nullptr, storage::OrderKind::Mkt, storage::TifType::Rod),
                               engine::OrderOrigin::BotTier);
        CHECK(ca.kind != SubmitKind::Submitted);
        e.clock.set_utc_ms(tpe("2026-12-07", 15));
        CHECK(submit(e, draft("2330", Action::Buy, 1000, "1000", storage::OrderKind::Lmt, storage::TifType::Rod)).block_code ==
              BlockCode::MarketClosed);
        CHECK(e.mock->place_calls == calls);
    }

    TEST_CASE("TW closing auction books a definitely-unsent rejected row (p0_guards parity)") {
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 13, 27), false);
        e.mock->quotes["2330"] = px("1000");
        e.mock->limits = {px("900"), px("1100")};  // a TW MKT BUY reserves cash at today's limit-up
        e.set_cash(money("10000000"));
        const auto ca = submit(e, draft("2330", Action::Buy, 1000, nullptr, storage::OrderKind::Mkt, storage::TifType::Rod));
        REQUIRE(ca.kind == SubmitKind::Rejected);
        CHECK(ca.message.find("13:25–13:30") != std::string::npos);
        CHECK(e.ledger->get_order_by_id(ca.order.id)->status == OrderStatus::Rejected);
        CHECK(ca.reject_category == core::RejectCategory::MarketClosed);
        CHECK(e.mock->place_calls == 0);
    }

    TEST_CASE("spot orders: TW whole + odd split, idempotent replay, US off-hours queue + trigger at the open") {
        Env e(core::BrokerType::ShioajiTwSim, tpe("2026-12-07", 10), false);
        e.mock->quotes["2330"] = px("1000");
        e.set_cash(money("10000000"));
        engine::ManualOrderRequest r;
        r.symbol = "2330";
        r.action = Action::Buy;
        r.quantity = Shares::of(1300);
        r.limit_price = px("1000");
        r.idempotency_key = "spot-key-0001";
        const auto res = engine::place_spot_order(*e.ctx, *e.gw, r);
        CHECK(res["split_legs_count"] == 2);
        CHECK(e.mock->placed.size() == 2);
        CHECK(e.mock->placed[0].quantity == Shares::of(1000));
        CHECK(e.mock->placed[1].quantity == Shares::of(300));
        const auto again = engine::place_spot_order(*e.ctx, *e.gw, r);
        CHECK(again["idempotent_replay"] == true);
        CHECK(e.mock->placed.size() == 2);
        r.symbol = "SMH";
        r.idempotency_key.clear();
        CHECK_THROWS_AS(engine::place_spot_order(*e.ctx, *e.gw, r), engine::EngineError);  // US ticker on a TW account

        Env u(core::BrokerType::Paper, ny("2026-12-07", 20), true);  // after the US close
        u.settings.enforce_rth_in_paper = true;
        u.md->set_override("SMH", px("100"));
        u.set_cash(money("10000"));
        engine::ManualOrderRequest q;
        q.symbol = "SMH";
        q.action = Action::Buy;
        q.quantity = Shares::of(5);
        q.limit_price = px("101");
        const auto queued = engine::place_spot_order(*u.ctx, *u.gw, q);
        REQUIRE(queued["queued"] == true);
        const std::string comp_id = queued["compensation"]["id"].get<std::string>();
        CHECK(engine::buy_reservations(*u.ctx, u.settings).all.is_positive());  // the intent reserves cash
        CHECK(engine::execute_due_spot_intents(*u.ctx, *u.gw).empty());          // target date not reached
        u.clock.set_utc_ms(ny("2026-12-08", 10, 30));
        const auto out = engine::execute_due_spot_intents(*u.ctx, *u.gw);
        REQUIRE(out.size() == 1);
        CHECK(u.ledger->get_compensation_order(comp_id)->status == core::CompStatus::Executed);
        CHECK(u.ledger->get_manual_position("SMH")->shares == Shares::of(5));
    }

    TEST_CASE("AccountActor: strand-serialized commands + concurrent lock-free snapshot readers") {
        Env e(core::BrokerType::Paper, ny("2026-12-07", 11), true);
        e.md->set_override("SMH", px("100"));
        e.set_cash(money("100000"));
        asio::io_context io;
        auto guard = asio::make_work_guard(io);
        std::vector<std::thread> pool;
        for (int i = 0; i < 3; ++i) pool.emplace_back([&io] { io.run(); });
        engine::EngineDeps d;
        d.account = core::BrokerType::Paper;
        d.ledger = e.ledger.get();
        d.broker = e.broker;
        d.clock = &e.clock;
        d.calendar = &e.cal;
        d.settings = [s = e.settings] { return s; };
        {
            engine::AccountActor actor(io.get_executor(), d);
            CHECK_FALSE(actor.snapshot()->recovery_complete);
            const auto rep = actor.start();
            CHECK(rep.pending_found == 0);
            CHECK(actor.snapshot()->recovery_complete);
            std::atomic<bool> stop{false};
            std::atomic<std::int64_t> reads{0};
            std::atomic<bool> monotonic{true};
            std::vector<std::thread> readers;
            for (int i = 0; i < 4; ++i) {
                readers.emplace_back([&] {
                    std::uint64_t last = 0;
                    while (!stop.load()) {
                        const auto s = actor.snapshot();
                        if (s->version < last) monotonic = false;
                        last = s->version;
                        if (s->free_local_cash.is_negative()) monotonic = false;
                        ++reads;
                    }
                });
            }
            std::atomic<int> concurrent{0};
            std::atomic<int> max_concurrent{0};
            std::vector<std::thread> writers;
            for (int w = 0; w < 4; ++w) {
                writers.emplace_back([&] {
                    for (int k = 0; k < 5; ++k) {
                        actor.post_sync([&](engine::EngineContext&, engine::OrderGateway& gw) {
                            const int c = ++concurrent;
                            int prev = max_concurrent.load();
                            while (c > prev && !max_concurrent.compare_exchange_weak(prev, c)) {
                            }
                            engine::SubmitIntent in;
                            in.draft = draft("SMH", Action::Buy, 1, "95");
                            const auto out = gw.submit(std::move(in));
                            --concurrent;
                            return out.kind;
                        });
                    }
                });
            }
            for (auto& t : writers) t.join();
            // nested post_sync from inside the strand runs inline (no self-deadlock)
            const int nested = actor.post_sync([&](engine::EngineContext&, engine::OrderGateway&) {
                return actor.post_sync([](engine::EngineContext& c, engine::OrderGateway&) {
                    return static_cast<int>(c.db().list_open_orders().size());
                });
            });
            CHECK(nested == 20);
            std::atomic<bool> async_ran{false};
            actor.post_async([&](engine::EngineContext&, engine::OrderGateway&) { async_ran = true; });
            actor.post_sync([](engine::EngineContext&, engine::OrderGateway&) {});  // FIFO on the strand
            CHECK(async_ran.load());
            stop = true;
            for (auto& t : readers) t.join();
            CHECK(max_concurrent.load() == 1);
            CHECK(monotonic.load());
            CHECK(reads.load() > 0);
            const auto snap = actor.snapshot();
            CHECK(snap->open_orders.size() == 20);
            CHECK(snap->reserved_buy == money("1901.60"));
            CHECK(actor.post_sync([](engine::EngineContext& c, engine::OrderGateway&) { return c.mutations(); }) > 0);
        }
        guard.reset();
        io.stop();
        for (auto& t : pool) t.join();
    }
}
