// M2 red-team fixes, storage / core side:
//   P1-5  transition whitelist additions (NeedsReview -> CancelPending, Filled -> Unknown, RestingLimit -> Failed)
//   P1-6  reentrant atomic(): a multi-step fill settlement is ONE transaction - an exception mid-way rolls back every
//         step, a swallowed nested failure can never be committed, nested scopes never issue a second BEGIN
//   P2-7  corrupt global settings fail closed
//   P2-10 secrets temp files: random name + O_EXCL (a planted "<name>.tmp" is never used), 0600 on POSIX, no leftovers
//   P2-11 Windows environment read through the wide API (CJK values survive as UTF-8)
#include "doctest_include.hpp"

#include "core/enums.hpp"
#include "storage/config_db.hpp"
#include "storage/ledger_db.hpp"
#include "storage/secrets_store.hpp"

#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>

#if defined(_WIN32)
#include <cstdlib>
#else
#include <cstdlib>
#include <sys/stat.h>
#endif

using namespace gt;
using namespace gt::storage;
namespace fs = std::filesystem;
using core::BrokerType;

namespace {

constexpr const char* kNow = "2026-12-06T10:00:00+00:00";

struct Tmp {
    fs::path p;
    Tmp() {
        std::random_device rd;
        p = fs::temp_directory_path() / ("gt_m2rt_" + std::to_string(rd()) + std::to_string(rd()));
        fs::create_directories(p);
    }
    ~Tmp() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
};

core::Px px(const char* s) { return core::parse_px(s).value(); }
core::Money money(const char* s) { return core::parse_money(s).value(); }

OrderRecord order(const std::string& id) {
    OrderRecord o;
    o.id = id;
    o.broker_order_id = "B-" + id;
    o.symbol = "SMH";
    o.quantity = core::Shares::of(10);
    o.limit_price = px("100");
    o.notional_usd = money("1000");
    o.status = core::OrderStatus::Submitted;
    o.created_at = kNow;
    return o;
}

std::size_t count_tmp_files(const fs::path& dir) {
    std::size_t n = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path().extension() == ".tmp") ++n;
    }
    return n;
}

}  // namespace

TEST_SUITE("m2.redteam.enums") {
    TEST_CASE("P1-5: emergency cancel of a reviewed order, manual fill reversal, failed legacy resting row") {
        CHECK(core::can_transition(core::OrderStatus::NeedsReview, core::OrderStatus::CancelPending));
        CHECK(core::can_transition(core::TrancheStatus::Filled, core::TrancheStatus::Unknown));
        CHECK(core::can_transition(core::TierStatus::Filled, core::TierStatus::Unknown));
        CHECK(core::can_transition(core::CompStatus::RestingLimit, core::CompStatus::Failed));
        // the whitelist is still a whitelist
        CHECK_FALSE(core::can_transition(core::OrderStatus::Filled, core::OrderStatus::CancelPending));
        CHECK_FALSE(core::can_transition(core::TrancheStatus::Skipped, core::TrancheStatus::Unknown));
        CHECK_FALSE(core::can_transition(core::CompStatus::Failed, core::CompStatus::RestingLimit));
        CHECK(core::can_transition(core::TrancheStatus::Filled, core::TrancheStatus::Waiting));
        CHECK(core::can_transition(core::TierStatus::Filled, core::TierStatus::Armed));
    }
}

TEST_SUITE("m2.redteam.atomic") {
    TEST_CASE("P1-6: fill + order + pools + bot + idempotency settle in ONE transaction; a crash rolls back all") {
        Tmp t;
        LedgerDb l(t.p / "grid_trader_paper.db", BrokerType::Paper);
        const AccountPools before = l.get_pools(kNow);
        OrderRecord o = order("ord-atomic");
        l.save_order(o);
        OrderFill f;
        f.order_id = o.id;
        f.broker_order_id = o.broker_order_id;
        f.symbol = "SMH";
        f.action = "BUY";
        f.delta_qty = core::Shares::of(10);
        f.cum_filled_qty = core::Shares::of(10);
        f.fill_price = px("100");
        f.notional_usd = money("1000");
        f.created_at = kNow;
        BotConfig b;
        b.id = "bot-atomic";
        b.name = "SMH";
        b.symbol = "SMH";
        b.budget_usd = core::Money::from_units(1000);
        const auto settle = [&](bool crash) {
            l.atomic([&] {
                CHECK(l.db().tx_depth() == 1);
                OrderRecord filled = o;
                filled.status = core::OrderStatus::Filled;
                l.save_order(filled);
                CHECK(l.db().tx_depth() == 1);  // the inner scope closed; the outer transaction is still open
                CHECK(l.db().in_transaction());
                CHECK(l.record_order_fill(f));
                AccountPools p = l.get_pools(kNow);
                p.broker_cash_usd = p.broker_cash_usd - money("1000");
                l.save_pools(p, p.version, std::nullopt, kNow);
                l.save_bot(b, kNow);
                l.set_kv("idem:fill-ord-atomic-10", "{\"ok\":true}", kNow);
                if (crash) throw std::runtime_error("crash mid-settlement");
            });
        };
        CHECK_THROWS_AS(settle(true), std::runtime_error);
        CHECK(l.db().tx_depth() == 0);
        CHECK_FALSE(l.db().in_transaction());
        CHECK(l.get_order_by_id("ord-atomic")->status == core::OrderStatus::Submitted);
        CHECK(l.list_order_fills("ord-atomic").empty());
        CHECK(l.get_pools(kNow).broker_cash_usd == before.broker_cash_usd);
        CHECK(l.get_pools(kNow).version == before.version);
        CHECK_FALSE(l.get_bot("bot-atomic").has_value());
        CHECK_FALSE(l.get_kv("idem:fill-ord-atomic-10").has_value());
        settle(false);  // the same settlement without the crash lands completely
        CHECK(l.get_order_by_id("ord-atomic")->status == core::OrderStatus::Filled);
        CHECK(l.list_order_fills("ord-atomic").size() == 1U);
        CHECK(l.get_pools(kNow).broker_cash_usd == before.broker_cash_usd - money("1000"));
        CHECK(l.get_pools(kNow).version == before.version + 1);
        CHECK(l.get_bot("bot-atomic").has_value());
        CHECK(l.get_kv("idem:fill-ord-atomic-10") == std::optional<std::string>("{\"ok\":true}"));
        // results pass through; the (order_id, cum_filled_qty) dedupe still holds inside a transaction
        CHECK(l.atomic([&] { return l.record_order_fill(f); }) == false);
        CHECK(l.list_order_fills("ord-atomic").size() == 1U);
    }

    TEST_CASE("P1-6: a swallowed nested failure is never committed; clean early exits do not poison") {
        Tmp t;
        LedgerDb l(t.p / "grid_trader_paper.db", BrokerType::Paper);
        CHECK_THROWS_AS(l.atomic([&] {
            l.save_order(order("ord-a"));
            try {
                l.atomic([&] {
                    l.save_order(order("ord-b"));
                    throw std::runtime_error("inner failure");
                });
            } catch (const std::runtime_error&) {  // a caller that "handles" it must not get a half commit
            }
        }),
                        SqliteError);
        CHECK_FALSE(l.get_order_by_id("ord-a").has_value());
        CHECK_FALSE(l.get_order_by_id("ord-b").has_value());
        CHECK(l.db().tx_depth() == 0);
        CHECK_FALSE(l.db().tx_rollback_only());
        // a method that returns early WITHOUT writing (no matching compensation row) leaves the transaction healthy
        l.atomic([&] {
            CHECK_FALSE(l.claim_compensation_order("missing", core::CompStatus::Queued));
            l.save_order(order("ord-c"));
        });
        CHECK(l.get_order_by_id("ord-c").has_value());
    }

    TEST_CASE("P1-6: SqliteTx nesting rules on a raw connection") {
        SqliteDb db = SqliteDb::open_memory();
        db.exec("CREATE TABLE t(x INTEGER)");
        {
            SqliteTx outer(db);
            CHECK_FALSE(outer.nested());
            {
                SqliteTx inner(db);
                CHECK(inner.nested());
                CHECK(db.tx_depth() == 2);
                db.exec("INSERT INTO t VALUES (1)");
                inner.commit();  // closes the scope only
            }
            CHECK(db.in_transaction());
            CHECK(db.tx_depth() == 1);
            outer.commit();
        }
        CHECK_FALSE(db.in_transaction());
        CHECK(db.tx_depth() == 0);
        {
            SqliteTx reader(db, TxMode::Deferred);
            CHECK_THROWS_AS(SqliteTx(db, TxMode::Immediate), std::logic_error);  // write inside a read: refused
            CHECK(db.tx_depth() == 1);
            { SqliteTx nested_reader(db, TxMode::Deferred); nested_reader.commit(); }
            reader.commit();
        }
        CHECK(db.tx_depth() == 0);
        const int rows = db.atomic([&] {
            db.exec("INSERT INTO t VALUES (2)");
            SqliteStmt st = db.prepare("SELECT COUNT(*) FROM t");
            return st.step() ? static_cast<int>(st.col_int(0)) : -1;
        });
        CHECK(rows == 2);
        CHECK_THROWS_AS(db.atomic([&] {
            db.exec("INSERT INTO t VALUES (3)");
            throw std::runtime_error("x");
        }),
                        std::runtime_error);
        SqliteStmt st = db.prepare("SELECT COUNT(*) FROM t");
        REQUIRE(st.step());
        CHECK(st.col_int(0) == 2);
    }
}

TEST_SUITE("m2.redteam.config") {
    TEST_CASE("P2-7: a present-but-corrupt settings row throws ConfigCorruptError; absent stays {}") {
        Tmp t;
        ConfigDb c(t.p / "grid_trader.db");
        CHECK(c.global_settings_raw().empty());
        for (const char* bad : {"{not json", "[1,2]", "\"str\"", "null", ""}) {
            CAPTURE(bad);
            c.set_kv("settings", bad, kNow);
            CHECK_THROWS_AS(c.global_settings_raw(), ConfigCorruptError);
            CHECK(c.active_account_id() == BrokerType::Paper);  // read-only view selection keeps working
            CHECK_THROWS_AS(c.set_active_account_id(BrokerType::PaperTw, kNow), ConfigCorruptError);
            CHECK(c.get_kv("settings") == std::optional<std::string>(bad));  // never overwritten
        }
        c.set_kv("settings", "{\"broker_type\":\"paper_tw\"}", kNow);
        CHECK(c.global_settings_raw()["broker_type"] == "paper_tw");
    }
}

TEST_SUITE("m2.redteam.secrets") {
    TEST_CASE("P2-10: random temp name + O_EXCL; a planted <name>.tmp is never touched; 0600; no leftovers") {
        Tmp t;
        const fs::path target = t.p / ".gridtrader_secrets.enc";
        const fs::path planted = t.p / ".gridtrader_secrets.enc.tmp";  // the OLD predictable temp name
        { std::ofstream(planted, std::ios::binary) << "ATTACKER-CONTROLLED"; }
        write_file_atomic(target, "payload-1", true, true);
        write_file_atomic(target, "payload-2", true, true);
        CHECK(read_file(target) == std::optional<std::string>("payload-2"));
        CHECK(read_file(planted) == std::optional<std::string>("ATTACKER-CONTROLLED"));
        CHECK(count_tmp_files(t.p) == 1U);  // only the planted file: our temp files are always renamed away
#if !defined(_WIN32)
        struct stat st{};
        REQUIRE(::stat(target.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0600);
#endif
        const fs::path store_dir = t.p / "store";
        SecretsStore store(store_dir, [](std::string_view) -> std::optional<std::string> { return std::nullopt; });
        store.save_all({{"shioaji_api_key", "K"}}, "paper");
        store.save_all({{"shioaji_secret_key", "S"}}, "paper");
        CHECK(store.load_all("paper", std::nullopt).at("shioaji_api_key") == "K");
        CHECK(store.load_all("paper", std::nullopt).at("shioaji_secret_key") == "S");
        CHECK(count_tmp_files(store_dir) == 0U);
#if !defined(_WIN32)
        REQUIRE(::stat((store_dir / ".gridtrader_secret.key").c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0600);
        REQUIRE(::stat((store_dir / ".gridtrader_secrets.enc").c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0600);
#endif
    }

    TEST_CASE("P2-11: process_env() returns UTF-8 for non-ASCII values (wide API on Windows)") {
        const std::string value = "C:\\憑證\\永豐\\Sinopac.pfx";
#if defined(_WIN32)
        REQUIRE(_wputenv_s(L"GT_M2RT_UTF8_PROBE", L"C:\\\x6191\x8B49\\\x6C38\x8C50\\Sinopac.pfx") == 0);
#else
        REQUIRE(::setenv("GT_M2RT_UTF8_PROBE", value.c_str(), 1) == 0);
#endif
        const auto got = process_env()("GT_M2RT_UTF8_PROBE");
        REQUIRE(got.has_value());
        CHECK(*got == value);
        CHECK_FALSE(process_env()("GT_M2RT_DEFINITELY_UNSET_9f2c").has_value());
#if defined(_WIN32)
        (void)_wputenv_s(L"GT_M2RT_UTF8_PROBE", L"");
#else
        (void)::unsetenv("GT_M2RT_UTF8_PROBE");
#endif
    }
}
