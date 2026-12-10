// M2 storage tests, part 1: SQLite RAII (WAL pragmas, BEGIN IMMEDIATE + BUSY back-off), schema, CRUD of all 12
// tables, compensation queue never truncating live intents, pools allow-list, legacy resting_limit migration,
// read-only mode, secrets store (4-level priority, refuse-to-overwrite), idempotency, kill marker, K-bar cache.
#include "doctest_include.hpp"

#include "core/crypto.hpp"
#include "storage/codec_settings.hpp"
#include "storage/config_db.hpp"
#include "storage/data_store.hpp"
#include "storage/idempotency.hpp"
#include "storage/kbar_store.hpp"
#include "storage/kill_marker.hpp"
#include "storage/ledger_db.hpp"
#include "storage/schema.hpp"
#include "storage/secrets_store.hpp"

#include <chrono>
#include <filesystem>
#include <random>
#include <thread>

using namespace gt;
using namespace gt::storage;
namespace fs = std::filesystem;
using core::BrokerType;

namespace {

constexpr const char* kNow = "2026-12-04T15:30:00+00:00";

struct Tmp {
    fs::path p;
    Tmp() {
        std::random_device rd;
        p = fs::temp_directory_path() / ("gt_m2s_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(p);
    }
    ~Tmp() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
};

core::Px px(const char* s) { return core::parse_px(s).value(); }
core::Money money(const char* s) { return core::parse_money(s).value(); }

QueuedCompensationOrder comp(const std::string& id, core::CompStatus st, const std::string& created) {
    QueuedCompensationOrder c;
    c.id = id;
    c.symbol = "SMH";
    c.quantity = core::Shares::of(1);
    c.original_trigger_price = px("100");
    c.reason = "r";
    c.status = st;
    c.created_at = created;
    return c;
}

OrderRecord order(const std::string& id, core::OrderStatus st) {
    OrderRecord o;
    o.id = id;
    o.broker_order_id = "B-" + id;
    o.symbol = "SMH";
    o.quantity = core::Shares::of(10);
    o.limit_price = px("100");
    o.notional_usd = money("1000");
    o.status = st;
    o.created_at = kNow;
    return o;
}

EnvLookup env_of(std::map<std::string, std::string> vars) {
    return [vars](std::string_view n) -> std::optional<std::string> {
        const auto it = vars.find(std::string(n));
        return it == vars.end() ? std::nullopt : std::optional<std::string>(it->second);
    };
}

}  // namespace

TEST_SUITE("m2.sqlite") {
    TEST_CASE("open applies WAL / FULL / busy_timeout / foreign_keys / bounded auto-checkpoint; passive checkpoint") {
        Tmp t;
        SqliteDb db = SqliteDb::open(t.p / "x.db");
        CHECK(db.pragma_text("journal_mode") == "wal");
        CHECK(db.pragma_text("synchronous") == "2");
        CHECK(db.pragma_text("busy_timeout") == "8000");
        CHECK(db.pragma_text("foreign_keys") == "1");
        CHECK(db.pragma_text("wal_autocheckpoint") == "1000");
        db.exec("CREATE TABLE t(a INTEGER)");
        for (int i = 0; i < 50; ++i) db.prepare("INSERT INTO t VALUES (?)").bind(1, i).run();
        const auto [log, done] = db.checkpoint_passive();
        CHECK(log > 0);
        CHECK(done == log);
    }

    TEST_CASE("BEGIN IMMEDIATE retries SQLITE_BUSY with back-off, then succeeds or gives up after 3 attempts") {
        Tmp t;
        OpenOptions fast;
        fast.busy_timeout_ms = 10;
        SqliteDb a = SqliteDb::open(t.p / "busy.db", fast);
        SqliteDb b = SqliteDb::open(t.p / "busy.db", fast);
        a.exec("CREATE TABLE t(a)");
        {
            SqliteTx hold(a);
            RetryPolicy p;
            const auto start = std::chrono::steady_clock::now();
            CHECK_THROWS_AS(SqliteTx(b, TxMode::Immediate, p), SqliteError);
            CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(100));  // 30 + 80 ms back-off
            try {
                SqliteTx again(b);
            } catch (const SqliteError& e) {
                CHECK(e.busy());
            }
        }
        {
            auto hold = std::make_unique<SqliteTx>(a);
            std::thread release([&hold] {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                hold->commit();
            });
            SqliteTx got(b);
            CHECK(got.attempts() >= 2);
            got.commit();
            release.join();
        }
        {
            SqliteTx rolled(a);
            a.exec("INSERT INTO t VALUES (1)");
        }  // destructor: ROLLBACK
        SqliteStmt st = a.prepare("SELECT COUNT(*) FROM t");
        REQUIRE(st.step());
        CHECK(st.col_int(0) == 0);
    }

    TEST_CASE("schema: 12 tables + 4 indexes, idempotent, legacy orders table migrated") {
        Tmp t;
        SqliteDb db = SqliteDb::open(t.p / "legacy.db");
        db.exec("CREATE TABLE orders (id TEXT PRIMARY KEY, symbol TEXT NOT NULL, status TEXT NOT NULL, "
                "notional_usd REAL NOT NULL, data TEXT NOT NULL, created_at TEXT NOT NULL)");
        db.exec(R"(INSERT INTO orders VALUES ('o1', 'SMH', 'filled', 1.5, '{"broker_order_id": "B-77"}', 'x'))");
        apply_ledger_schema(db);
        apply_ledger_schema(db);
        CHECK(has_ledger_schema(db));
        SqliteStmt st = db.prepare("SELECT broker_order_id FROM orders WHERE id = 'o1'");
        REQUIRE(st.step());
        CHECK(st.col_text(0) == "B-77");
        SqliteStmt n = db.prepare("SELECT COUNT(*) FROM sqlite_master WHERE type = 'table'");
        REQUIRE(n.step());
        CHECK(n.col_int(0) == 12);
    }
}

TEST_SUITE("m2.ledger") {
    TEST_CASE("CRUD over every table, fill dedupe, statuses, snapshot") {
        Tmp t;
        LedgerDb l(LedgerDb::path_for(t.p / "grid_trader.db", BrokerType::ShioajiLive), BrokerType::ShioajiLive);
        CHECK(l.path().filename().string() == "grid_trader_shioaji_live.db");
        BotConfig b;
        b.id = "bot-1";
        b.name = "n";
        b.symbol = "SMH";
        b.budget_usd = money("1000");
        b = l.save_bot(b, kNow);
        CHECK(b.created_at == kNow);
        CHECK(l.get_bot("bot-1")->budget_usd == money("1000"));
        CHECK(l.list_bots().size() == 1U);
        for (const auto st : {core::OrderStatus::Submitted, core::OrderStatus::NeedsReview, core::OrderStatus::Filled,
                              core::OrderStatus::PendingSubmit}) {
            l.save_order(order(std::string(core::to_string(st)), st));
        }
        CHECK(l.list_orders().size() == 4U);
        CHECK(l.list_open_orders().size() == 2U);       // submitted + pending_submit
        CHECK(l.list_reserved_orders().size() == 3U);   // + needs_review
        CHECK(l.list_needs_review_orders().size() == 1U);
        CHECK(l.get_order_by_broker_id("B-filled")->status == core::OrderStatus::Filled);
        CHECK_FALSE(l.delete_order("filled"));  // only unsent pending_submit rows can be deleted
        CHECK(l.delete_order("pending_submit"));
        OrderFill f{"", "filled", "B-filled", "SMH", "BUY", core::Shares::of(5), core::Shares::of(5), px("100.1235"),
                    money("500.6172"), money("0.405"), kNow};
        CHECK(l.record_order_fill(f));
        CHECK_FALSE(l.record_order_fill(f));  // UNIQUE(order_id, cum_filled_qty)
        const auto fills = l.list_order_fills("filled");
        REQUIRE(fills.size() == 1U);
        CHECK(fills[0].notional_usd == money("500.62"));  // round(notional, 2)
        CHECK(fills[0].fee_usd == money("0.40"));          // half-even
        CHECK(l.monthly_traded_volume("2026-12") == money("500.62"));
        CashflowEntry e;
        e.id = "cf";
        e.bot_id = "bot-1";
        e.created_at = kNow;
        l.save_ledger_entry(e);
        CHECK(l.list_ledger().size() == 1U);
        ManualPosition m;
        m.symbol = " tsla ";
        m.shares = core::Shares::of(3);
        l.save_manual_position(m, kNow);
        CHECK(l.get_manual_position("TSLA")->updated_at == kNow);
        ManualRealizedPnl r;
        r.id = "r1";
        r.symbol = "tsla";
        r.realized_pnl_usd = money("10.005");
        l.save_manual_realized_pnl(r);
        CHECK(l.total_manual_realized_pnl() == money("10"));
        CustomEtf etf;
        etf.id = "etf";
        etf.ticker = "AIX";
        etf.name = "x";
        l.save_custom_etf(etf, kNow);
        CHECK(l.get_custom_etf("etf")->updated_at == kNow);
        PendingSignal s;
        s.id = "sig";
        s.bot_id = "bot-1";
        s.created_at = kNow;
        l.save_signal(s);
        CHECK(l.expire_legacy_pending_signals(kNow) == 1);
        CHECK(l.list_signals()[0].status == SignalStatus::Expired);
        l.set_kv("custom", "v", kNow);
        CHECK(l.get_kv("custom") == "v");
        const auto snap = l.portfolio_snapshot(kNow);
        CHECK(snap.bots.valid.size() == 1U);
        CHECK(snap.manual_positions.valid.size() == 1U);
        CHECK(snap.custom_etfs.valid.size() == 1U);
        // a corrupt row is reported, never fatal for the *_safe readers
        l.db().exec(R"(INSERT INTO bots VALUES ('bad', 'X', 'monitoring', '{"id": 1}', 'z', 'z'))");
        const auto safe = l.list_bots_safe();
        CHECK(safe.valid.size() == 1U);
        REQUIRE(safe.corrupt.size() == 1U);
        CHECK(safe.corrupt[0].id == "bad");
        CHECK(l.delete_bot("bot-1"));
    }

    TEST_CASE("list_compensation_orders never truncates live intents; claim / update_if_status; resting migration") {
        Tmp t;
        LedgerDb l(t.p / "grid_trader_paper.db", BrokerType::Paper);
        for (int i = 0; i < 150; ++i) {
            l.save_compensation_order(comp("q" + std::to_string(i), i % 3 == 0 ? core::CompStatus::Processing
                                                                               : core::CompStatus::Queued,
                                           "2026-01-01T00:00:" + std::to_string(10 + i % 50)),
                                      kNow);
        }
        for (int i = 0; i < 120; ++i) l.save_compensation_order(comp("d" + std::to_string(i), core::CompStatus::Executed, "2027"), kNow);
        CHECK(l.list_compensation_orders().size() == 250U);                 // 150 live + latest 100 finished
        CHECK(l.list_compensation_orders(std::nullopt, 0).size() == 150U);  // live rows are NEVER cut
        CHECK(l.list_compensation_orders(std::string("executed")).size() == 120U);
        CHECK(l.claim_compensation_order("q1", core::CompStatus::Queued));
        CHECK_FALSE(l.claim_compensation_order("q1", core::CompStatus::Queued));
        CHECK(l.get_compensation_order("q1")->status == core::CompStatus::Processing);
        auto legacy = comp("rest", core::CompStatus::RestingLimit, "2025");
        legacy.action = core::Action::Sell;
        legacy.resting_limit_price = px("275.5");
        legacy.min_sell_floor_price = px("270");
        l.save_compensation_order(legacy, kNow);
        auto buy = comp("rest-buy", core::CompStatus::RestingLimit, "2025");
        buy.resting_limit_price = px("90");
        buy.max_buy_limit_price = px("95");
        l.save_compensation_order(buy, kNow);
        const auto migrated = l.migrate_legacy_resting_compensations(false, core::Market::TW);
        CHECK(migrated.size() == 2U);
        const auto sell = l.get_compensation_order("rest").value();
        CHECK(sell.status == core::CompStatus::Queued);
        CHECK(sell.min_sell_floor_price == px("275.5"));
        CHECK(sell.original_trigger_price == px("275.5"));
        CHECK_FALSE(sell.resting_limit_price.has_value());
        CHECK(sell.wait_code == "gap_wait");
        CHECK(sell.resolution_note == "舊版軟體鎖價單已轉為真實限價單，於每個交易日08:30 起以 ROD掛在鎖定價位續等成交");
        CHECK(l.get_compensation_order("rest-buy")->max_buy_limit_price == px("90"));
    }

    TEST_CASE("pools: simulated cash allow-list, optimistic version, kill switch") {
        Tmp t;
        LedgerDb live(t.p / "grid_trader_shioaji_live.db", BrokerType::ShioajiLive);
        const auto p0 = live.get_pools(kNow);
        CHECK(p0.broker_cash_usd.is_zero());
        CHECK(p0.balance_confirmed == false);
        CHECK(codec::is_pools_unconfirmed(p0, false));
        LedgerDb paper_tw(t.p / "grid_trader_paper_tw.db", BrokerType::PaperTw);
        CHECK(paper_tw.get_pools(kNow).broker_cash_usd == money("700000"));
        LedgerDb sim(t.p / "grid_trader_shioaji_sim.db", BrokerType::ShioajiSim);
        CHECK(sim.get_pools(kNow).broker_cash_usd == money("53962"));
        auto p = live.get_pools(kNow);
        p.broker_cash_usd = money("100");
        const auto saved = live.save_pools(p, p.version, true, kNow);
        CHECK(saved.version == 2);
        CHECK(saved.balance_confirmed == true);
        CHECK_THROWS_AS(live.save_pools(p, 1, std::nullopt, kNow), std::invalid_argument);
        CHECK_FALSE(live.kill_switch_flag());
        live.set_kill_switch_only(true, kNow);
        CHECK(live.kill_switch_flag());
        CHECK(live.account_settings_raw()["broker_type"] == "shioaji_live");
    }

    TEST_CASE("read-only mode never creates or writes") {
        Tmp t;
        LedgerDb ro(t.p / "grid_trader_ibkr.db", BrokerType::Ibkr, OpenMode::ReadOnly);
        CHECK_FALSE(ro.available());
        CHECK(ro.list_bots().empty());
        CHECK(ro.get_pools(kNow).balance_confirmed == false);
        CHECK_THROWS_AS(ro.set_kv("a", "b", kNow), ReadOnlyViolation);
        CHECK_FALSE(fs::exists(t.p / "grid_trader_ibkr.db"));
        { LedgerDb rw(t.p / "grid_trader_ibkr.db", BrokerType::Ibkr); }
        LedgerDb ro2(t.p / "grid_trader_ibkr.db", BrokerType::Ibkr, OpenMode::ReadOnly);
        CHECK(ro2.available());
        (void)ro2.get_pools(kNow);
        CHECK_FALSE(ro2.get_kv("pools").has_value());  // default not persisted
    }
}

TEST_SUITE("m2.secrets") {
    TEST_CASE("encrypt / decrypt with the key file, 0600, four-level priority") {
        Tmp t;
        SecretsStore s(t.p, env_of({}));
        s.save_all({{"shioaji_api_key", "LIVE-KEY"}, {"telegram_bot_token", "123:abc"}}, "shioaji_live");
        CHECK(fs::exists(s.key_path()));
        CHECK(fs::exists(s.enc_path()));
#if !defined(_WIN32)
        CHECK((fs::status(s.enc_path()).permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
        CHECK((fs::status(s.key_path()).permissions() & fs::perms::all) == (fs::perms::owner_read | fs::perms::owner_write));
#endif
        auto v = s.load_all("shioaji_live");
        CHECK(v["shioaji_api_key"] == "LIVE-KEY");
        CHECK(v["telegram_bot_token"] == "123:abc");
        CHECK(s.load_all("shioaji_sim")["shioaji_api_key"].empty());  // never leaks across accounts
        const auto raw = s.load_stored_strict();
        CHECK(raw.count("shioaji_live:shioaji_api_key") == 1U);
        // legacy unscoped file key: only for the legacy owner scope
        s.rewrite_stored({{"shioaji_api_key", "LEGACY"}, {"shioaji_live:shioaji_api_key", "LIVE-KEY"}});
        CHECK(s.load_all("shioaji_sim", std::string("shioaji_sim"))["shioaji_api_key"] == "LEGACY");
        CHECK(s.load_all("shioaji_sim")["shioaji_api_key"].empty());
        // 1. strict scoped env > 2. scoped file > 3. legacy env (owner / paper only) > 4. legacy file
        SecretsStore e(t.p, env_of({{"GRIDTRADER_SHIOAJI_LIVE_API_KEY", " ENV-SCOPED "},
                                    {"GRIDTRADER_SHIOAJI_API_KEY", "ENV-LEGACY"}}));
        CHECK(e.load_all("shioaji_live")["shioaji_api_key"] == "ENV-SCOPED");
        CHECK(e.load_all("paper")["shioaji_api_key"] == "ENV-LEGACY");            // no owner recorded -> paper
        CHECK(e.load_all("shioaji_sim")["shioaji_api_key"].empty());              // never leaks into other accounts
        CHECK(e.load_all("ibkr", std::string("ibkr"))["shioaji_api_key"] == "LEGACY");  // legacy ENV never for ibkr (file level 4 only)
        CHECK(e.load_all("shioaji_sim", std::string("shioaji_sim"))["shioaji_api_key"] == "ENV-LEGACY");
        // save_changed: unchanged -> no write; env-supplied value never serialized
        CHECK_FALSE(e.save_changed({{"shioaji_api_key", "ENV-SCOPED"}}, "shioaji_live"));
        CHECK(e.save_changed({{"shioaji_api_key", "NEW"}}, "shioaji_tw_live"));
        CHECK(s.load_all("shioaji_tw_live")["shioaji_api_key"] == "NEW");
    }

    TEST_CASE("an undecryptable store is never overwritten") {
        Tmp t;
        SecretsStore good(t.p, env_of({}));
        good.save_all({{"shioaji_api_key", "KEEP-ME"}}, "shioaji_live");
        const auto before = read_file(good.enc_path()).value();
        SecretsStore wrong(t.p, env_of({{"GRIDTRADER_MASTER_KEY", "wrong master key"}}));
        CHECK(wrong.load_all("shioaji_live")["shioaji_api_key"].empty());
        CHECK(wrong.last_decrypt_failed());
        CHECK_THROWS_AS(wrong.save_all({{"shioaji_api_key", "X"}}, "shioaji_live"), SecretsDecryptError);
        CHECK_THROWS_AS(wrong.save_changed({{"shioaji_api_key", "X"}}, "shioaji_live"), SecretsDecryptError);
        CHECK_FALSE(wrong.save_changed({{"shioaji_api_key", ""}}, "shioaji_live"));  // nothing real to write
        CHECK_THROWS_AS(wrong.rewrite_stored({}), SecretsDecryptError);
        CHECK(read_file(good.enc_path()).value() == before);
        CHECK(good.load_all("shioaji_live")["shioaji_api_key"] == "KEEP-ME");
    }
}

TEST_SUITE("m2.misc_storage") {
    TEST_CASE("idempotency results and the kill-latch marker share Python's formats") {
        Tmp t;
        LedgerDb l(t.p / "grid_trader_paper.db", BrokerType::Paper);
        CHECK_FALSE(get_idempotency_result(l, "k-0000001").has_value());
        nlohmann::ordered_json payload = nlohmann::ordered_json::object();
        payload["order_id"] = "o-1";
        payload["ok"] = true;
        save_idempotency_result(l, "  k-0000001 ", payload, kNow);
        CHECK(l.get_kv("idem:k-0000001") == R"({"order_id": "o-1", "ok": true})");  // json.dumps layout
        CHECK(get_idempotency_result(l, "k-0000001")->dump() == payload.dump());
        l.set_kv("idem:broken", "[1, 2]", kNow);
        // P1-25: existing corrupt idempotency row MUST fail closed (never silently allow duplicate execution).
        CHECK_THROWS_AS((void)get_idempotency_result(l, "broken"), codec::CodecError);
        CHECK(is_valid_idempotency_key("abc:DEF-12_3.4"));
        CHECK_FALSE(is_valid_idempotency_key("short"));
        CHECK_FALSE(is_valid_idempotency_key("has space 123"));
        CHECK_FALSE(kill_marker_present(t.p, BrokerType::ShioajiLive));
        CHECK(write_kill_marker(t.p, BrokerType::ShioajiLive, kNow));
        CHECK(kill_marker_present(t.p, BrokerType::ShioajiLive));
        CHECK(kill_marker_path(t.p, BrokerType::ShioajiLive).filename().string() == ".emergency_kill_latch_shioaji_live.flag");
        CHECK(read_kill_marker(t.p, BrokerType::ShioajiLive) == std::string("kill_switch=1\nts=") + kNow + "\n");
        clear_kill_marker(t.p, BrokerType::ShioajiLive);
        CHECK_FALSE(kill_marker_present(t.p, BrokerType::ShioajiLive));
    }

    TEST_CASE("K-bar cache: sanitize + load + metadata") {
        Tmp t;
        KbarStore k(t.p / "market_kbar_cache.sqlite3");
        k.save("US", "SMH",
               {{"2026-12-02", px("10"), px("9"), px("8"), px("11"), -5}, {"2026-12-01", px("1"), px("2"), px("0.5"), px("1.5"), 7},
                {"bad", px("1"), px("1"), px("1"), px("1"), 1}, {"2026-12-03", px("0"), px("1"), px("1"), px("1"), 1},
                {"2026-12-01", px("2"), px("3"), px("1"), px("2.5"), 9}},
               "yahoo", "2026-12-03", "", kNow);
        const auto s = k.load("US", "SMH").value();
        REQUIRE(s.bars.size() == 2U);
        CHECK(s.bars[0].close == px("2.5"));  // duplicate date: last wins
        CHECK(s.bars[1].high == px("11"));    // high widened to cover close
        CHECK(s.bars[1].volume == 0);
        CHECK(s.meta.bar_count == 2);
        CHECK_FALSE(k.load("US", "QQQ").has_value());
        CHECK(k.list_meta().size() == 1U);
    }

    TEST_CASE("config DB: active account fallback, session key, stock split merge, settings merge") {
        Tmp t;
        ConfigDb c(t.p / "grid_trader.db");
        CHECK(c.active_account_id() == BrokerType::Paper);
        c.set_kv("settings", R"({"broker_type": "shioaji_tw_live"})", kNow);
        CHECK(c.active_account_id() == BrokerType::ShioajiTwLive);
        c.set_active_account_id(BrokerType::ShioajiLive, kNow);
        CHECK(c.active_account_id() == BrokerType::ShioajiLive);
        const std::string k1 = c.session_signing_key(kNow);
        CHECK(k1.size() == 32U);
        CHECK(c.get_kv("session_signing_key")->size() == 64U);
        ConfigDb again(t.p / "grid_trader.db");
        CHECK(again.session_signing_key(kNow) == k1);
        c.merge_stock_splits("nvda", {{"2024-06-07", core::Ratio::from_units(10)}}, "2026-12-01", kNow);
        c.merge_stock_splits("NVDA", {{"2024-06-10", core::Ratio::from_units(10)}, {"2024-01-01", core::Ratio::from_units(1)}},
                             "2026-11-01", kNow);
        const auto [splits, synced] = c.get_stock_splits("NVDA");
        REQUIRE(splits.size() == 1U);  // date correction replaced, ratio 1.0 dropped
        CHECK(splits[0].split_date == "2024-06-10");
        CHECK(synced == "2026-12-01");  // never moves backwards
        DataStoreOptions o;
        o.data_dir = t.p;
        o.mode = OpenMode::ReadWrite;
        o.env = env_of({});
        DataStore store(o);
        store.secrets().save_all({{"shioaji_api_key", "K"}, {"shioaji_secret_key", "S"}}, "shioaji_live");
        store.ledger(BrokerType::ShioajiLive).set_kv("account_settings", R"({"account_label": "主帳", "kill_switch": true})", kNow);
        const auto s = store.settings_for(BrokerType::ShioajiLive);
        CHECK(s.account_label == "主帳");
        CHECK(s.kill_switch);
        CHECK(s.shioaji_api_key == "K");
        CHECK(s.broker_type == BrokerType::ShioajiLive);
        CHECK_FALSE(s.shioaji_simulation);
        CHECK(store.settings_for(BrokerType::ShioajiSim).shioaji_simulation);
    }
}
