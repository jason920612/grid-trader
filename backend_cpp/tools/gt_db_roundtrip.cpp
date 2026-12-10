// GridTrader route C - gt_db_roundtrip: the C++ half of tools/parity/db_roundtrip.py.
//
//   gt_db_roundtrip roundtrip --data-dir DIR [--write-kill-marker ACCOUNT] [--put-idem ACCOUNT KEY]
//       Reads EVERY table of grid_trader.db, every grid_trader_{account}.db present and market_kbar_cache.sqlite3
//       through the typed codecs into memory, then deletes and re-inserts everything (one transaction per file);
//       re-encrypts .gridtrader_secrets.enc with a fresh nonce; reports the idempotency results and kill markers it
//       READ (written by Python) and optionally writes its own marker / idempotency result.  JSON report on stdout.
//   gt_db_roundtrip fresh --data-dir DIR
//       Creates brand-new config / ledger / K-bar files with the C++ schema (sqlite_master comparison).
//   gt_db_roundtrip try-save-secret --data-dir DIR
//       Attempts to store a new secret; with an undecryptable store this MUST be refused (file untouched).
#include "core/civil_time.hpp"
#include "core/clock.hpp"
#include "storage/data_store.hpp"
#include "storage/idempotency.hpp"
#include "storage/kbar_store.hpp"
#include "storage/kill_marker.hpp"
#include "storage/ledger_rows.hpp"
#include "storage/schema.hpp"

#include <iostream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

using namespace gt;
using Json = nlohmann::ordered_json;

std::string now_iso() { return core::format_iso_utc(core::SystemClock{}.now_utc_ms()); }

Json roundtrip_db(const std::filesystem::path& path) {
    storage::SqliteDb db = storage::SqliteDb::open(path, storage::OpenOptions{false, 8000, true});
    const storage::TableDump dump = storage::dump_tables(db);
    storage::restore_tables(db, dump);
    db.checkpoint_passive();
    Json counts = Json::object();
    for (const auto& [k, v] : dump.counts()) counts[k] = v;
    return counts;
}

int cmd_roundtrip(const std::filesystem::path& dir, const std::vector<std::string>& args) {
    Json report = Json::object();
    storage::DataStoreOptions o;
    o.data_dir = dir;
    o.mode = storage::OpenMode::ReadWrite;
    storage::DataStore store(o);  // opens + validates the config DB (schema already present)
    Json files = Json::object();
    files["grid_trader.db"] = roundtrip_db(dir / "grid_trader.db");
    for (const auto aid : storage::kAccountIds) {
        const auto p = store.ledger_path(aid);
        if (std::filesystem::exists(p)) files[storage::utf8_path(p.filename())] = roundtrip_db(p);
    }
    report["files"] = std::move(files);
    std::size_t symbols = 0;
    if (std::filesystem::exists(store.kbar_cache_path())) {
        storage::KbarStore kbars(store.kbar_cache_path());
        std::vector<storage::KbarSeries> all;
        for (const auto& m : kbars.list_meta()) {
            if (auto s = kbars.load(m.market, m.symbol)) all.push_back(std::move(*s));
        }
        for (const auto& s : all) kbars.restore(s);
        symbols = all.size();
        kbars.db().checkpoint_passive();
    }
    report["kbar_symbols"] = symbols;
    if (std::filesystem::exists(store.secrets().enc_path())) {
        const auto raw = store.secrets().load_stored_strict();
        store.secrets().rewrite_stored(raw);
        report["secrets_keys"] = raw.size();
        Json seen = Json::object();
        for (const auto aid : storage::kAccountIds) {
            const auto vals = store.secrets().load_all(core::to_string(aid), std::nullopt);
            seen[std::string(core::to_string(aid))] = vals.at("shioaji_api_key");
        }
        report["secrets_api_key_by_scope"] = std::move(seen);
    }
    Json markers = Json::object();
    Json idem = Json::object();
    for (const auto aid : storage::kAccountIds) {
        if (auto m = storage::read_kill_marker(dir, aid)) markers[std::string(core::to_string(aid))] = *m;
        if (std::filesystem::exists(store.ledger_path(aid))) {
            if (auto r = storage::get_idempotency_result(store.ledger(aid), "py-idem-key-0001")) {
                idem[std::string(core::to_string(aid))] = *r;
            }
        }
    }
    report["kill_markers_read"] = std::move(markers);
    report["idempotency_read"] = std::move(idem);
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--write-kill-marker" && i + 1 < args.size()) {
            const auto aid = core::parse_enum<core::BrokerType>(args[++i]).value();
            report["kill_marker_written"] = storage::write_kill_marker(dir, aid, now_iso());
        } else if (args[i] == "--put-idem" && i + 2 < args.size()) {
            const auto aid = core::parse_enum<core::BrokerType>(args[i + 1]).value();
            Json payload = Json::object();
            payload["writer"] = "gridtrader_cpp";
            payload["order_id"] = "ord-cpp-1";
            payload["ok"] = true;
            storage::save_idempotency_result(store.ledger(aid), args[i + 2], payload, now_iso());
            store.ledger(aid).checkpoint();
            i += 2;
        }
    }
    store.checkpoint_all();
    std::cout << report.dump() << std::endl;
    return 0;
}

int cmd_fresh(const std::filesystem::path& dir) {
    storage::DataStoreOptions o;
    o.data_dir = dir;
    o.mode = storage::OpenMode::ReadWrite;
    storage::DataStore store(o);
    (void)store.ledger(core::BrokerType::Paper);
    (void)store.ledger(core::BrokerType::ShioajiTwLive);
    storage::KbarStore kbars(store.kbar_cache_path());
    store.checkpoint_all();
    std::cout << R"({"fresh":true})" << std::endl;
    return 0;
}

int cmd_try_save_secret(const std::filesystem::path& dir) {
    storage::SecretsStore secrets(dir);
    Json r = Json::object();
    try {
        secrets.save_changed({{"shioaji_api_key", "CPP-NEW-KEY"}}, "shioaji_live");
        r["refused"] = false;
    } catch (const storage::SecretsDecryptError& e) {
        r["refused"] = true;
        r["error"] = e.what();
    }
    r["last_decrypt_failed"] = secrets.last_decrypt_failed();
    std::cout << r.dump() << std::endl;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4 || std::string(argv[2]) != "--data-dir") {
        std::cerr << "usage: gt_db_roundtrip (roundtrip|fresh|try-save-secret) --data-dir DIR [options]\n";
        return 2;
    }
    const std::string cmd = argv[1];
    const auto dir = gt::storage::path_from_utf8(argv[3]);
    std::vector<std::string> rest(argv + 4, argv + argc);
    try {
        if (cmd == "roundtrip") return cmd_roundtrip(dir, rest);
        if (cmd == "fresh") return cmd_fresh(dir);
        if (cmd == "try-save-secret") return cmd_try_save_secret(dir);
    } catch (const std::exception& e) {
        std::cerr << "gt_db_roundtrip: " << e.what() << "\n";
        return 1;
    }
    std::cerr << "gt_db_roundtrip: unknown command " << cmd << "\n";
    return 2;
}
