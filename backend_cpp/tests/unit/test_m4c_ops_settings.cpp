// M4-C2 ops-settings: storage::save_settings (database.py save_settings of a fixed-mode Database: global / account /
// secret routing, fields_to_update scoping, Python json.dumps byte layout, legacy credential flag, read-only and
// corrupt-row refusals), storage::reset_ledger, engine::reset_paper_sandbox, engine::apply_settings and
// engine::seed_initial_demo_data_if_empty on a real read-write DataStore (temp dir, no process environment) with
// PaperBrokers + fault-injecting brokers, plus the Phase 20 market-semantic wording of every produced text.
#include "m4b_support.hpp"
#include "phase20_wording.hpp"

#include "engine/account_ops.hpp"
#include "engine/cash_gate.hpp"
#include "storage/codec_settings.hpp"
#include "storage/data_store.hpp"
#include "storage/settings_writer.hpp"

#include <set>

using namespace m4b;
using core::BrokerType;

namespace {

const std::string kRefused = "僅限紙上模擬（Paper）帳號可重置測試帳本；永豐模擬／實盤與 IBKR 帳號不可重置";
const std::string kResetDone = "已清空模擬盤測試帳本與部位";
const std::string kBound = "多帳號模式請使用頂部帳號切換器（/api/accounts/switch），不可直接覆寫已綁定帳號的券商類型";
const std::string kProximity = "拉遠自動撤單門檻 (proximity_withdraw_pct) 必須大於逼近預掛門檻 (proximity_stage_pct)";
constexpr std::array<BrokerType, 5> kNonPaper{BrokerType::ShioajiSim, BrokerType::ShioajiLive, BrokerType::Ibkr,
                                              BrokerType::ShioajiTwSim, BrokerType::ShioajiTwLive};

struct Rig {
    TempDir dir;
    core::ManualClock clock{ny("2026-12-07", 11), 1'000'000};
    market::TwseCalendarRegistry cal;
    m3test::MockHttp http;  // every Yahoo request 404s: quotes come from overrides / the catalog
    std::unique_ptr<storage::DataStore> store;

    Rig() { store = open(storage::OpenMode::ReadWrite); }
    [[nodiscard]] std::unique_ptr<storage::DataStore> open(storage::OpenMode m) const {
        storage::DataStoreOptions o;
        o.data_dir = dir.path();
        o.mode = m;
        o.env = [](std::string_view) { return std::optional<std::string>{}; };  // never the real environment
        return std::make_unique<storage::DataStore>(o);
    }
    [[nodiscard]] std::string now() const { return core::format_iso_utc(clock.now_utc_ms()); }
    storage::AppSettings settings(BrokerType a) const { return store->settings_for(a); }
    void save(BrokerType a, const storage::AppSettings& s, const std::set<std::string>& fields) const {
        storage::save_settings(*store, a, s, fields, now());
    }
    std::string row(const char* key) const { return store->config().get_kv(key).value_or("<none>"); }
    std::string acct_row(BrokerType a) const { return store->ledger(a).get_kv("account_settings").value_or("<none>"); }
};

// One account engine on the rig's DataStore (settings provider = DataStore::settings_for, like AccountManager).
struct Acct {
    std::unique_ptr<feeds::MarketDataProvider> md;
    std::shared_ptr<broker::IBroker> broker;
    std::vector<engine::EngineEvent> events;
    std::unique_ptr<engine::EngineContext> ctx;

    Acct(Rig& rig, BrokerType a) {
        if (core::is_paper(a)) {
            const core::Market m = core::market_of(a);
            md = std::make_unique<feeds::MarketDataProvider>(feeds::MdpOptions{m, 60'000, true, true}, rig.http, rig.clock, rig.cal);
            broker = std::make_shared<broker::PaperBroker>(broker::PaperOptions{m, Ratio::from_raw(80'000), {}}, *md, rig.clock, rig.cal);
        } else {
            broker = std::make_shared<MockBroker>(a);
        }
        engine::EngineDeps d;
        d.account = a;
        d.ledger = &rig.store->ledger(a);
        d.broker = broker;
        d.clock = &rig.clock;
        d.calendar = &rig.cal;
        d.calendar_rw = &rig.cal;
        storage::DataStore* st = rig.store.get();
        d.settings = [st, a] { return st->settings_for(a); };
        d.marker_dir = rig.dir.path();
        d.on_event = [this](const engine::EngineEvent& e) { events.push_back(e); };
        ctx = std::make_unique<engine::EngineContext>(std::move(d));
        ctx->set_recovery_complete(true);
    }
    broker::PaperBroker& paper() { return dynamic_cast<broker::PaperBroker&>(*broker); }
    storage::LedgerDb& db() { return ctx->db(); }
};

std::int64_t rows(storage::LedgerDb& l, const std::string& table) {
    auto st = l.db().prepare("SELECT COUNT(*) FROM " + table);
    REQUIRE(st.step());
    return st.col_int(0);
}

storage::BotConfig plain_bot(const std::string& id, const std::string& sym) {
    storage::BotConfig b;
    b.id = id;
    b.name = sym + " 測試機器人";
    b.symbol = sym;
    b.budget_usd = money("1000");
    return b;
}

broker::BrokerOrderRequest limit_buy(const char* sym, std::int64_t qty, const char* limit) {
    broker::BrokerOrderRequest r;
    r.symbol = core::Symbol(sym);
    r.quantity = Shares::of(qty);
    r.limit_price = core::OrderPx::snap(px(limit), px("0.0001"), core::Round::HalfEven).value();
    return r;
}

engine::Json J(const char* text) { return engine::Json::parse(text); }

engine::ApplySettingsResult apply(Acct& a, Rig& rig, const char* patch, const std::optional<std::string>& pin = std::nullopt,
                                  bool clear_pin = false) {
    return engine::apply_settings(*a.ctx, *rig.store, J(patch), false, pin, clear_pin);
}

}  // namespace

TEST_SUITE("m4c.ops_settings") {
    TEST_CASE("save_settings: global / account / secret routing, fields_to_update scoping, Python byte layout") {
        Rig rig;
        auto& cfg = rig.store->config();
        cfg.set_kv("settings",
                   R"({"color_scheme": "us", "default_currency": "USD", "telegram_bot_token": "", "telegram_chat_id": "", )"
                   R"("access_pin": "", "access_pin_hash": "", "broker_type": "shioaji_live"})",
                   rig.now());
        rig.store->ledger(BrokerType::Paper)
            .set_kv("account_settings",
                    R"({"kill_switch": true, "fee_rate_pct": 0.08, "shioaji_secret_key": "", "broker_type": "paper", "shioaji_simulation": false})",
                    rig.now());
        storage::AppSettings s = rig.settings(BrokerType::Paper);
        CHECK(s.kill_switch);
        s.fee_rate_pct = ratio("0.12");
        s.monthly_fee_cap_usd = money("60000");
        s.color_scheme = storage::ColorScheme::Tw;
        s.telegram_chat_id = "chat-1";
        s.telegram_bot_token = "tg-token-123";
        s.account_label = "紙上實驗室";
        s.tw_fee_discount = ratio("0.5");  // not in fields_to_update -> never written
        s.kill_switch = false;             // idem (the kill switch has its own writer)
        rig.save(BrokerType::Paper, s,
                 {"fee_rate_pct", "monthly_fee_cap_usd", "color_scheme", "telegram_chat_id", "telegram_bot_token", "account_label"});
        // Python dict order: existing keys keep their place, new secret keys appended in SECRET_FIELDS order,
        // broker_type kept (bound accounts never re-point the foreground account), floats as repr()
        CHECK(rig.row("settings") ==
              R"({"color_scheme": "tw", "default_currency": "USD", "telegram_bot_token": "", "telegram_chat_id": "chat-1", )"
              R"("access_pin": "", "access_pin_hash": "", "broker_type": "shioaji_live", "shioaji_api_key": "", )"
              R"("shioaji_secret_key": "", "shioaji_ca_path": "", "shioaji_ca_password": "", "shioaji_person_id": ""})");
        CHECK(rig.acct_row(BrokerType::Paper) ==
              R"({"kill_switch": true, "fee_rate_pct": 0.12, "broker_type": "paper", "shioaji_simulation": false, )"
              R"("account_label": "紙上實驗室", "monthly_fee_cap_usd": 60000.0})");
        // the secret went to the encrypted store only (global secret: every scope sees it)
        CHECK(rig.row("settings").find("tg-token") == std::string::npos);
        CHECK(rig.acct_row(BrokerType::Paper).find("tg-token") == std::string::npos);
        CHECK(rig.store->secrets().load_all("paper").at("telegram_bot_token") == "tg-token-123");
        // the existing codec readers (DataStore::settings_for) read the rows back
        const auto sp = rig.settings(BrokerType::Paper);
        CHECK(sp.fee_rate_pct == ratio("0.12"));
        CHECK(sp.monthly_fee_cap_usd == money("60000"));
        CHECK(sp.color_scheme == storage::ColorScheme::Tw);
        CHECK(sp.telegram_chat_id == "chat-1");
        CHECK(sp.telegram_bot_token == "tg-token-123");
        CHECK(sp.account_label == "紙上實驗室");
        CHECK(sp.kill_switch);
        CHECK(sp.tw_fee_discount == storage::AppSettings{}.tw_fee_discount);
        CHECK(sp.broker_type == BrokerType::Paper);
        const auto sl = rig.settings(BrokerType::ShioajiLive);  // global fields shared, account fields isolated
        CHECK(sl.color_scheme == storage::ColorScheme::Tw);
        CHECK(sl.telegram_bot_token == "tg-token-123");
        CHECK(sl.fee_rate_pct == storage::AppSettings{}.fee_rate_pct);
        CHECK(sl.account_label.empty());
        CHECK_FALSE(rig.store->ledger(BrokerType::ShioajiLive).get_kv("account_settings").has_value());

        // scoping: an account-only update leaves the global row byte-identical (and vice versa)
        const std::string global_before = rig.row("settings");
        auto s2 = rig.settings(BrokerType::Paper);
        s2.open_buffer_minutes = 7;
        s2.color_scheme = storage::ColorScheme::Us;  // not listed -> not written
        rig.save(BrokerType::Paper, s2, {"open_buffer_minutes"});
        CHECK(rig.row("settings") == global_before);
        CHECK(rig.acct_row(BrokerType::Paper).find(R"("monthly_fee_cap_usd": 60000.0, "open_buffer_minutes": 7})") != std::string::npos);
        const std::string acct_before = rig.acct_row(BrokerType::Paper);
        s2.telegram_chat_id = "chat-2";
        rig.save(BrokerType::Paper, s2, {"telegram_chat_id"});
        CHECK(rig.acct_row(BrokerType::Paper) == acct_before);
        CHECK(rig.settings(BrokerType::ShioajiTwLive).telegram_chat_id == "chat-2");
        CHECK(rig.settings(BrokerType::Paper).color_scheme == storage::ColorScheme::Tw);
        CHECK(rig.settings(BrokerType::Paper).open_buffer_minutes == 7);

        // global broker_type: a padded valid id is stripped, anything else falls back to "paper"
        cfg.set_kv("settings", R"({"broker_type": " paper_tw "})", rig.now());
        s2.default_currency = storage::Currency::Twd;
        rig.save(BrokerType::ShioajiSim, s2, {"default_currency"});
        CHECK(rig.row("settings") ==
              R"({"broker_type": "paper_tw", "shioaji_api_key": "", "shioaji_secret_key": "", "shioaji_ca_path": "", )"
              R"("shioaji_ca_password": "", "shioaji_person_id": "", "telegram_bot_token": "", "default_currency": "TWD"})");
        for (const char* bad : {R"({"broker_type": 7})", R"({"broker_type": "nasdaq"})", R"({"broker_type": null})", "{}"}) {
            cfg.set_kv("settings", bad, rig.now());
            rig.save(BrokerType::ShioajiSim, s2, {"default_currency"});
            CHECK(storage::codec::parse_json(rig.row("settings"))["broker_type"] == "paper");
        }
        // a forced account row: broker_type / shioaji_simulation always name the bound account
        auto sim = rig.settings(BrokerType::ShioajiSim);
        sim.broker_type = BrokerType::ShioajiLive;  // a stale value can never leak into the row
        rig.save(BrokerType::ShioajiSim, sim, {"broker_type", "fee_rate_pct"});
        CHECK(rig.acct_row(BrokerType::ShioajiSim) == R"({"broker_type": "shioaji_sim", "fee_rate_pct": 0.08, "shioaji_simulation": true})");
    }

    TEST_CASE("save_settings: scoped secrets, legacy owner clear, legacy flag, read-only and corrupt-row refusals") {
        Rig rig;
        auto& cfg = rig.store->config();
        cfg.set_kv("legacy_credentials_need_assignment", "1", rig.now());
        auto p = rig.settings(BrokerType::Paper);
        p.shioaji_api_key = "PAPER-KEY";
        p.telegram_bot_token = "NOT-LISTED";
        rig.save(BrokerType::Paper, p, {"shioaji_api_key"});
        CHECK(rig.row("legacy_credentials_need_assignment") == "1");  // paper is not a Shioaji account
        CHECK(rig.settings(BrokerType::Paper).shioaji_api_key == "PAPER-KEY");
        CHECK(rig.settings(BrokerType::Paper).telegram_bot_token.empty());  // secret scope = fields_to_update only
        auto sim = rig.settings(BrokerType::ShioajiSim);
        sim.shioaji_api_key = "   ";
        rig.save(BrokerType::ShioajiSim, sim, {"shioaji_api_key"});
        CHECK(rig.row("legacy_credentials_need_assignment") == "1");  // a blank credential does not count
        sim.shioaji_api_key = "SIM-KEY";
        rig.save(BrokerType::ShioajiSim, sim, {"shioaji_api_key"});
        CHECK(rig.row("legacy_credentials_need_assignment") == "0");
        CHECK(rig.settings(BrokerType::ShioajiSim).shioaji_api_key == "SIM-KEY");
        CHECK(rig.settings(BrokerType::ShioajiLive).shioaji_api_key.empty());
        CHECK(rig.settings(BrokerType::Paper).shioaji_api_key == "PAPER-KEY");
        CHECK(rig.acct_row(BrokerType::ShioajiSim) == "<none>");  // a secrets-only save writes no SQLite row

        // P2-1: clearing a legacy (unscoped) credential of the legacy owner persists an explicit "" (never resurrected)
        rig.store->secrets().save_all({{"shioaji_api_key", "LEGACY-STORED-KEY"}}, "global");
        cfg.set_kv("legacy_secrets_owner_mode", "shioaji_tw_sim", rig.now());
        CHECK(rig.settings(BrokerType::ShioajiTwSim).shioaji_api_key == "LEGACY-STORED-KEY");
        auto tw = rig.settings(BrokerType::ShioajiTwSim);
        tw.shioaji_api_key = "";
        rig.save(BrokerType::ShioajiTwSim, tw, {"shioaji_api_key"});
        CHECK(rig.settings(BrokerType::ShioajiTwSim).shioaji_api_key.empty());
        CHECK(rig.open(storage::OpenMode::ReadWrite)->settings_for(BrokerType::ShioajiTwSim).shioaji_api_key.empty());

        // read-only data store: refused before anything is written
        const auto ro = rig.open(storage::OpenMode::ReadOnly);
        CHECK_THROWS_AS(storage::save_settings(*ro, BrokerType::Paper, p, {"fee_rate_pct"}, rig.now()), storage::ReadOnlyViolation);

        // M2 P2-7: a corrupt global row is never overwritten, and nothing (not even the secret) is written first
        auto q = rig.settings(BrokerType::Paper);
        q.telegram_bot_token = "NEW-TOKEN";
        q.color_scheme = storage::ColorScheme::Tw;
        cfg.set_kv("settings", "[1, 2]", rig.now());
        CHECK_THROWS_AS(rig.save(BrokerType::Paper, q, {"color_scheme", "telegram_bot_token"}), storage::ConfigCorruptError);
        CHECK(rig.row("settings") == "[1, 2]");
        CHECK(rig.store->secrets().load_all("paper").at("telegram_bot_token").empty());
        // an account-only save does not need the global row
        q.fee_rate_pct = ratio("0.2");
        rig.save(BrokerType::Paper, q, {"fee_rate_pct"});
        CHECK(rig.acct_row(BrokerType::Paper).find(R"("fee_rate_pct": 0.2)") != std::string::npos);
    }

    TEST_CASE("reset_ledger: every trading table + pools / velocity / archived ETF PnL wiped, demo_seeded_once set") {
        Rig rig;
        auto& l = rig.store->ledger(BrokerType::Paper);
        l.db().exec(
            "INSERT INTO bots VALUES ('b1', 'SMH', 'monitoring', '{}', 't', 't');"
            "INSERT INTO pending_signals VALUES ('s1', 'b1', 'pending', '{}', 't');"
            "INSERT INTO orders VALUES ('o1', 'PPR-1', 'b1', NULL, 'SMH', 'filled', 100, '{}', 't');"
            "INSERT INTO order_fills(id, order_id, broker_order_id, symbol, action, delta_qty, cum_filled_qty, fill_price, "
            "notional_usd, fee_usd, created_at) VALUES ('f1', 'o1', 'PPR-1', 'SMH', 'BUY', 1, 1, 100, 100, 0, 't');"
            "INSERT INTO cashflow_ledger VALUES ('c1', 'b1', 'SMH', '{}', 't');"
            "INSERT INTO manual_positions VALUES ('SMH', '{}', 't');"
            "INSERT INTO custom_etfs VALUES ('e1', 'ABC', '{}', 't', 't');"
            "INSERT INTO manual_realized_pnl VALUES ('m1', 'o1', 'SMH', 0, '{}', 't');"
            "INSERT INTO compensation_queue VALUES ('q1', 'SMH', 'queued', '{}', 't');");
        for (const char* k : {"pools", "velocity_guard_state", "archived_custom_etf_realized_pnl_usd", "idem:abc", "account_settings"}) {
            l.set_kv(k, "{}", rig.now());
        }
        const std::vector<std::string> tables{"bots", "pending_signals", "orders", "order_fills", "cashflow_ledger",
                                              "manual_positions", "custom_etfs", "manual_realized_pnl", "compensation_queue"};
        for (const auto& t : tables) CHECK(rows(l, t) == 1);
        storage::reset_ledger(l, rig.now());
        for (const auto& t : tables) CHECK(rows(l, t) == 0);
        for (const char* k : {"pools", "velocity_guard_state", "archived_custom_etf_realized_pnl_usd"}) CHECK_FALSE(l.get_kv(k).has_value());
        CHECK(l.get_kv("idem:abc").has_value());          // exactly Python's key list, nothing else
        CHECK(l.get_kv("account_settings").has_value());  // settings survive a sandbox reset
        CHECK(l.get_kv("demo_seeded_once") == "1");
        storage::reset_ledger(l, rig.now());  // idempotent
        CHECK(l.get_kv("demo_seeded_once") == "1");
        CHECK(rows(rig.store->ledger(BrokerType::PaperTw), "bots") == 0);
        const auto ro = rig.open(storage::OpenMode::ReadOnly);
        CHECK_THROWS_AS(storage::reset_ledger(ro->ledger(BrokerType::Paper), rig.now()), storage::ReadOnlyViolation);
    }

    TEST_CASE("reset_paper_sandbox: ledger, overrides, resting / cancelled paper orders and cash state cleared; refused elsewhere") {
        Rig rig;
        Acct us(rig, BrokerType::Paper);
        us.md->set_override("SMH", px("100"));
        us.db().save_bot(plain_bot("bot-a", "SMH"), rig.now());
        auto pools = us.ctx->pools();
        pools.broker_cash_usd = money("1234");
        us.ctx->save_pools(pools, true);
        const auto rest = us.paper().place_order(limit_buy("SMH", 10, "50"));
        const auto gone = us.paper().place_order(limit_buy("SMH", 10, "60"));
        REQUIRE(rest.status == broker::OrderOutcome::Submitted);
        us.paper().cancel_order(gone.broker_order_id);
        CHECK(us.paper().resting_count() == 1);
        CHECK(us.paper().get_order_status(gone.broker_order_id)->status == broker::TradeStatus::Cancelled);
        auto& cb = us.ctx->cash_block();
        cb.active = true;
        cb.alert_notified = true;
        cb.last_reason = "x";
        cb.blocked["SMH"] = {};
        cb.last_alert_mono["SMH:insufficient_cash"] = 1;
        cb.last_recovery_alert_mono = 5;
        us.ctx->balance().post_snap.emplace_back("ord-x", engine::PostSnapBuy{});
        us.ctx->balance().last_observed_avail = money("1");
        const auto gen0 = us.ctx->balance().gen;
        us.ctx->last_cash_report().supported = true;
        us.ctx->last_cash_report().status = "mismatch";
        const auto m0 = us.ctx->mutations();

        const auto res = engine::reset_paper_sandbox(*us.ctx, us.md.get());
        CHECK(res.size() == 2);
        CHECK(res["ok"] == true);
        CHECK(res["message"] == kResetDone);
        CHECK(us.md->overrides().empty());
        CHECK(us.paper().resting_count() == 0);
        CHECK_FALSE(us.paper().get_order_status(rest.broker_order_id).has_value());
        CHECK_FALSE(us.paper().get_order_status(gone.broker_order_id).has_value());  // cancelled ids forgotten too
        CHECK(us.db().list_bots().empty());
        CHECK_FALSE(us.db().get_kv("pools").has_value());
        CHECK(us.ctx->pools().broker_cash_usd == storage::codec::default_pools_for_account(BrokerType::Paper).broker_cash_usd);
        CHECK(us.db().get_kv("demo_seeded_once") == "1");
        CHECK_FALSE(cb.active);
        CHECK_FALSE(cb.alert_notified);
        CHECK(cb.last_reason.empty());
        CHECK(cb.blocked.empty());
        CHECK(cb.last_alert_mono.empty());
        CHECK_FALSE(cb.last_recovery_alert_mono.has_value());
        CHECK(us.ctx->balance().post_snap.empty());
        CHECK_FALSE(us.ctx->balance().last_observed_avail.has_value());
        CHECK(us.ctx->balance().gen > gen0);
        CHECK_FALSE(us.ctx->last_cash_report().supported);
        CHECK(us.ctx->last_cash_report().status == "unavailable");
        CHECK(us.ctx->mutations() > m0);
        REQUIRE_FALSE(us.events.empty());
        CHECK(us.events.back().type == "refresh");
        CHECK(us.events.back().payload["reset"] == true);
        CHECK_FALSE(engine::seed_initial_demo_data_if_empty(*us.ctx));  // P2-1: a reset sandbox is never re-seeded

        Acct tw(rig, BrokerType::PaperTw);
        tw.db().save_bot(plain_bot("bot-tw", "2330"), rig.now());
        CHECK(engine::reset_paper_sandbox(*tw.ctx, nullptr)["ok"] == true);  // md may be null
        CHECK(tw.db().list_bots().empty());
        for (const char* a : {"paper", "paper_tw"}) CHECK(phase20::semantic_violations({kResetDone}, a).empty());

        for (const auto a : kNonPaper) {
            Acct x(rig, a);
            x.db().save_bot(plain_bot("bot-keep", core::market_of(a) == core::Market::TW ? "2330" : "SMH"), rig.now());
            CHECK_THROWS_WITH_AS(engine::reset_paper_sandbox(*x.ctx, us.md.get()), kRefused.c_str(), engine::EngineError);
            CHECK(x.db().list_bots().size() == 1);
            CHECK_FALSE(x.db().get_kv("demo_seeded_once").has_value());
            CHECK(x.events.empty());
            // Python's refusal names the allowed / refused account kinds on purpose (KIND rule n/a), market-neutral
            CHECK(phase20::wrong_market_hits(kRefused, core::market_of(a) == core::Market::TW).empty());
        }
    }

    TEST_CASE("apply_settings: merge + persist patched fields, kill_switch ignored, PIN override global, proximity rule, broker_changed") {
        Rig rig;
        Acct paper(rig, BrokerType::Paper);
        Acct live(rig, BrokerType::ShioajiLive);
        Acct sim(rig, BrokerType::ShioajiSim);
        rig.store->ledger(BrokerType::ShioajiLive).set_kill_switch_only(true, rig.now());
        const auto m0 = live.ctx->mutations();
        auto r = apply(live, rig, R"({"fee_rate_pct": 0.12, "color_scheme": "tw", "kill_switch": false})");
        CHECK_FALSE(r.broker_changed);
        CHECK(r.settings.kill_switch);  // never touched (only /api/kill-switch writes it)
        CHECK(r.settings.fee_rate_pct == ratio("0.12"));
        CHECK(rig.store->ledger(BrokerType::ShioajiLive).kill_switch_flag());
        CHECK(rig.acct_row(BrokerType::ShioajiLive) ==
              R"({"kill_switch": true, "broker_type": "shioaji_live", "shioaji_simulation": false, "fee_rate_pct": 0.12})");
        CHECK(live.ctx->mutations() > m0);
        CHECK(rig.settings(BrokerType::Paper).color_scheme == storage::ColorScheme::Tw);  // global
        CHECK(rig.settings(BrokerType::Paper).fee_rate_pct == storage::AppSettings{}.fee_rate_pct);  // isolated

        // PIN hash override: global, never clobbered by another account's later partial save
        apply(paper, rig, "{}", std::string("pbkdf2$old"));
        CHECK(rig.settings(BrokerType::ShioajiLive).access_pin_hash == "pbkdf2$old");
        apply(paper, rig, "{}", std::string("pbkdf2$new"));
        apply(live, rig, R"({"fee_rate_pct": 0.15})");
        CHECK(rig.settings(BrokerType::Paper).access_pin_hash == "pbkdf2$new");
        CHECK(rig.settings(BrokerType::ShioajiLive).access_pin_hash == "pbkdf2$new");
        CHECK(rig.settings(BrokerType::ShioajiLive).kill_switch);
        CHECK(rig.settings(BrokerType::ShioajiLive).fee_rate_pct == ratio("0.15"));
        CHECK(rig.settings(BrokerType::ShioajiLive).access_pin.empty());
        apply(sim, rig, "{}", std::string("ignored-when-clearing"), true);
        CHECK(rig.settings(BrokerType::Paper).access_pin_hash.empty());

        // proximity_withdraw_pct must exceed proximity_stage_pct (checked on the MERGED values, before any write)
        CHECK_THROWS_WITH_AS(apply(paper, rig, R"({"proximity_stage_pct": 5.0, "proximity_withdraw_pct": 2.0, "fee_rate_pct": 1.5})"),
                             kProximity.c_str(), engine::EngineError);
        CHECK_THROWS_WITH_AS(apply(paper, rig, R"({"proximity_stage_pct": 3, "proximity_withdraw_pct": 3.0})"), kProximity.c_str(),
                             engine::EngineError);
        CHECK_THROWS_WITH_AS(apply(paper, rig, R"({"proximity_withdraw_pct": 0.5})"), kProximity.c_str(), engine::EngineError);  // stored stage 0.8
        CHECK(rig.settings(BrokerType::Paper).fee_rate_pct == storage::AppSettings{}.fee_rate_pct);
        apply(paper, rig, R"({"proximity_stage_pct": 1.0, "proximity_withdraw_pct": 3.0})");
        CHECK(rig.settings(BrokerType::Paper).proximity_withdraw_pct == Ratio::from_units(3));
        CHECK_THROWS_WITH_AS(apply(paper, rig, R"({"proximity_withdraw_pct": 1.0})"), kProximity.c_str(), engine::EngineError);

        // a bound account never changes its broker type here (account switcher only); AppSettings rules apply
        CHECK_THROWS_WITH_AS(apply(paper, rig, R"({"broker_type": "shioaji_live", "fee_rate_pct": 1.5})"), kBound.c_str(),
                             engine::EngineError);
        CHECK(rig.settings(BrokerType::Paper).fee_rate_pct == storage::AppSettings{}.fee_rate_pct);
        CHECK(rig.settings(BrokerType::ShioajiLive).fee_rate_pct == ratio("0.15"));
        CHECK_NOTHROW(apply(paper, rig, R"({"broker_type": "paper"})"));
        CHECK_THROWS_AS(apply(paper, rig, R"({"fee_rate_pct": 6.0})"), engine::EngineError);
        CHECK_THROWS_AS(engine::apply_settings(*paper.ctx, *rig.store, J("[1]"), false, std::nullopt, false), engine::EngineError);

        // broker_changed = any shioaji_* value differs; credentials go to the scoped secrets store only
        r = apply(sim, rig, R"({"shioaji_api_key": "SIM-K1", "shioaji_person_id": "A123456789"})");
        CHECK(r.broker_changed);
        CHECK(r.settings.shioaji_api_key == "SIM-K1");
        CHECK(r.settings.shioaji_person_id == "A123456789");
        CHECK_FALSE(apply(sim, rig, R"({"shioaji_api_key": "SIM-K1"})").broker_changed);
        CHECK_FALSE(apply(sim, rig, R"({"fee_rate_pct": 0.1, "account_label": "永豐模擬"})").broker_changed);
        CHECK(rig.acct_row(BrokerType::ShioajiSim).find("SIM-K1") == std::string::npos);
        CHECK(rig.settings(BrokerType::ShioajiLive).shioaji_api_key.empty());
        CHECK(apply(sim, rig, R"({"shioaji_api_key": ""})").broker_changed);
        CHECK(rig.settings(BrokerType::ShioajiSim).shioaji_api_key.empty());
        CHECK(rig.settings(BrokerType::ShioajiSim).account_label == "永豐模擬");

        for (const auto a : storage::kAccountIds) {
            CHECK(phase20::semantic_violations({kProximity, kBound}, core::to_string(a)).empty());
        }
    }

    TEST_CASE("seed_initial_demo_data_if_empty: US paper only, once; SMH holding a filled T1 (+ order, fill, cash), GRID monitoring") {
        Rig rig;
        Acct us(rig, BrokerType::Paper);
        us.md->set_override("SMH", px("250"));
        us.md->set_override("GRID", px("100"));
        const auto smh_q = us.broker->get_quote("SMH");
        const auto cash0 = us.ctx->pools().broker_cash_usd;
        const auto m0 = us.ctx->mutations();
        CHECK(engine::seed_initial_demo_data_if_empty(*us.ctx));
        CHECK(us.ctx->mutations() > m0);
        auto& l = us.db();
        CHECK(l.list_bots().size() == 2);
        const auto smh = l.get_bot("bot-smh-01").value();
        // T1 = 19,272 x 25 % = 4,818.00 at 250 x 1.0008 -> 19 shares; 4,750.00 notional, 3.80 fee (0.08 %)
        CHECK(smh.name == "SMH 半導體寬網格 #1");
        CHECK(smh.status == core::BotStatus::Holding);
        CHECK(smh.total_shares == Shares::of(19));
        CHECK(smh.avg_cost == px("250"));
        CHECK(smh.t1_anchor_price == std::optional<Px>(px("250")));
        CHECK(smh.trailing_high_price == px("250"));
        CHECK(smh.reference_high == smh_q.high_52w);
        CHECK(smh.total_cost_basis == money("4753.8"));
        CHECK(smh.fees_paid_usd == money("3.8"));
        CHECK(smh.budget_usd == money("19272"));
        REQUIRE(smh.tranches.size() == 3);
        CHECK(smh.tranches[0].status == core::TrancheStatus::Filled);
        CHECK(smh.tranches[0].filled_shares == Shares::of(19));
        CHECK(smh.tranches[0].fill_price == std::optional<Px>(px("250")));
        CHECK(smh.tranches[0].filled_at.has_value());
        CHECK(smh.tranches[1].status == core::TrancheStatus::Waiting);
        CHECK(smh.tranches[1].trigger_price == px("225"));
        REQUIRE(smh.tp_tiers.size() == 3);
        Shares planned;
        for (const auto& t : smh.tp_tiers) planned = planned + t.planned_shares;
        CHECK(planned == Shares::of(19));
        const auto o = l.get_order_by_id("ord-seed-smh-1").value();
        CHECK(o.status == core::OrderStatus::Filled);
        CHECK(o.broker_order_id == "PPR-SEED0001");
        CHECK(o.bot_id == std::optional<std::string>("bot-smh-01"));
        CHECK(o.leg_type == std::optional<storage::LegType>(storage::LegType::Tranche));
        CHECK(o.leg_index == 1);
        CHECK(o.quantity == Shares::of(19));
        CHECK(o.filled_quantity == Shares::of(19));
        CHECK(o.notional_usd == money("4750"));
        CHECK(o.cum_filled_value_usd == money("4750"));
        CHECK(o.fee_usd == money("3.8"));
        CHECK(o.booked_fee_usd == money("3.8"));
        CHECK(o.note == "模擬盤示範建倉：第 1 批（25%）");
        const auto fills = l.list_order_fills("ord-seed-smh-1");
        REQUIRE(fills.size() == 1);
        CHECK(fills[0].delta_qty == Shares::of(19));
        CHECK(fills[0].notional_usd == money("4750"));
        CHECK(fills[0].fee_usd == money("3.8"));
        CHECK(us.ctx->pools().broker_cash_usd == cash0 - money("4753.8"));
        const auto grid = l.get_bot("bot-grid-02").value();
        CHECK(grid.name == "GRID 智慧電網寬網格 #2");
        CHECK(grid.status == core::BotStatus::Monitoring);
        CHECK(grid.total_shares == Shares{});
        REQUIRE(grid.tranches.size() == 3);
        CHECK(grid.tranches[0].trigger_price == px("100"));
        CHECK(grid.tranches[0].status == core::TrancheStatus::Waiting);
        CHECK(grid.tp_tiers.size() == 3);
        CHECK(l.get_kv("demo_seeded_once") == "1");
        CHECK(phase20::semantic_violations({smh.name, grid.name, o.note}, "paper").empty());

        CHECK_FALSE(engine::seed_initial_demo_data_if_empty(*us.ctx));  // once
        CHECK(l.list_bots().size() == 2);
        CHECK(l.list_orders().size() == 1);

        for (const auto a : {BrokerType::PaperTw, BrokerType::ShioajiSim, BrokerType::ShioajiLive, BrokerType::ShioajiTwLive}) {
            Acct x(rig, a);
            CHECK_FALSE(engine::seed_initial_demo_data_if_empty(*x.ctx));
            CHECK(x.db().list_bots().empty());
            CHECK_FALSE(x.db().get_kv("demo_seeded_once").has_value());
        }

        Rig rig2;  // an existing ledger is never seeded, only flagged
        Acct p2(rig2, BrokerType::Paper);
        p2.db().save_bot(plain_bot("bot-user", "QQQ"), rig2.now());
        CHECK_FALSE(engine::seed_initial_demo_data_if_empty(*p2.ctx));
        CHECK(p2.db().list_bots().size() == 1);
        CHECK(p2.db().get_kv("demo_seeded_once") == "1");
    }
}
