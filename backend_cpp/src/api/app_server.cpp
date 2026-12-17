// GridTrader route C - M4-C2 the live server (see app_server.hpp).
#include "api/app_server.hpp"
#include "api/ws.hpp"

#include "broker/broker_factory.hpp"
#include "broker/unconfigured_broker.hpp"
#include "core/civil_time.hpp"
#include "core/text.hpp"
#include "engine/account_ops.hpp"
#include "engine/etf/etf_fallback_hook.hpp"
#include "engine/monitor.hpp"
#include "market/calendar_twse.hpp"
#include "market/feeds/market_data_provider.hpp"
#include "market/feeds/tpex_openapi.hpp"
#include "market/feeds/twse_openapi.hpp"
#include "market/quote_board.hpp"
#include "notify/format.hpp"
#include "notify/telegram_notifier.hpp"
#include "storage/codec_settings.hpp"
#include "storage/kbar_store.hpp"

#include <asio/thread_pool.hpp>

namespace gt::api {
namespace {

using core::BrokerType;

}  // namespace

// M4-Fix-2 P1-20: the instance lock is the FIRST thing taken (member order) - before the DataStore opens a ledger.
// M5-Fix P1-F: the lock also refuses a data dir whose DB another process (the Python backend) holds open, and the
// HTTP port is bound + listening right after it: a port collision throws before ANY SQLite file is opened or created
// (the router's handlers are installed at the end; nothing is served before start()).
AppServer::AppServer(AppServerConfig cfg) : cfg_(std::move(cfg)), instance_lock_(storage::InstanceLock::acquire(cfg_.data_dir)) {
    ServerConfig sc;
    sc.host = cfg_.host;
    sc.port = cfg_.port;
    sc.max_body_bytes = 512 * 1024;   // D07-P1-1: cap per-request body for 768M cgroup headroom
    sc.worker_threads = std::max(cfg_.http_workers, 4);
    sc.max_pending_jobs = 128;
    sc.priority_threads = 4;  // M4-Fix-2 P1-18: the emergency kill lane (each kill may wait up to 15 s for a strand)
    sc.max_priority_jobs = 32;
    http_ = std::make_unique<HttpServer>(sc, ServerHandlers{});
    http_->bind();

    if (cfg_.clock == nullptr) system_clock_ = std::make_unique<core::SystemClock>();
    clock_ = cfg_.clock != nullptr ? cfg_.clock : system_clock_.get();

    storage::DataStoreOptions so;
    so.data_dir = cfg_.data_dir;
    so.mode = storage::OpenMode::ReadWrite;
    so.env = cfg_.env;
    store_ = std::make_unique<storage::DataStore>(so);
    auth_ = std::make_unique<AuthService>(*store_, *clock_, cfg_.env);
    statics_ = std::make_unique<StaticFiles>(cfg_.static_dir);
    calendar_ = std::make_unique<market::TwseCalendarRegistry>();
    try {
        kbar_store_ = std::make_unique<storage::KbarStore>(store_->kbar_cache_path());
    } catch (const std::exception&) {
        kbar_store_.reset();  // long history is optional (served from the network / synthetic)
    }
    board_ = std::make_unique<market::QuoteBoard>();
    quote_hub_ = std::make_shared<QuotePushHub>(cfg_.quote_push_interval_ms);
    book_hub_ = std::make_shared<MarketBookHub>(200);
    engine::etf::install_etf_fallback_catalog();  // offline quotes: watchlist catalog, then the custom-ETF constituents
    market_http_ = cfg_.market_http ? cfg_.market_http : std::make_shared<feeds::CurlHttpClient>();
    try {
        screener_ = std::make_unique<ScreenerService>(cfg_.data_dir / "screener_cache.db", market_http_, *clock_, cfg_.offline);
    } catch (const std::exception& ex) {
        engine::log_event(core::LogLevel::Warn, "screener_init_failed", {{"error", std::string(ex.what())}});
        screener_.reset();
    }

    broker::BrokerFactoryConfig bf;
    bf.python = cfg_.python_bin;
    bf.sidecar_script = cfg_.sidecar_dir / "sidecar.py";
    bf.shioaji_transport = cfg_.shioaji_transport;
    bf.shioaji_bin = cfg_.shioaji_bin;
    bf.runtime_dir = cfg_.data_dir / "sidecar_runtime";
    bf.log_dir = cfg_.data_dir / "logs";
    bf.offline_market_data = cfg_.offline;
    bf.paper_quote_board = cfg_.eval_mode == core::EvalMode::Event;  // M5: fresh tape trades price paper accounts too
    bf.on_live_quote = [weak_hub = std::weak_ptr<QuotePushHub>(quote_hub_)](core::BrokerType acct, const feeds::Quote& q) {
        if (auto hub = weak_hub.lock()) hub->on_quote(acct, q);
    };
    bf.on_live_book = [weak_bk = std::weak_ptr<MarketBookHub>(book_hub_)](core::BrokerType acct, const broker::LiveBookEvent& b) {
        if (auto hub = weak_bk.lock()) hub->on_book(acct, b);
    };
    bf.on_live_trade = [weak_bk = std::weak_ptr<MarketBookHub>(book_hub_)](core::BrokerType acct, const broker::LiveTradeEvent& t) {
        if (auto hub = weak_bk.lock()) hub->on_trade(acct, t);
    };
    factory_ = std::make_unique<broker::BrokerFactory>(bf, *clock_, *calendar_, *market_http_, *board_, kbar_store_.get());
    // audit P0-3 (account_manager.py set_split_store x4): every market data provider shares the persisted split
    // history + sync dates of the global config DB, so a restart never forgets a split nor its verification date
    for (const bool paper : {true, false}) {
        for (const core::Market m : {core::Market::US, core::Market::TW}) factory_->market_data(paper, m).set_split_store(&store_->config());
    }
    for (const core::Market m : {core::Market::US, core::Market::TW}) factory_->sim_market_data(m).set_split_store(&store_->config());

    pool_ = std::make_unique<asio::thread_pool>(static_cast<std::size_t>(std::max(cfg_.engine_threads, 1)));
    refresh_telegram_credentials();
    notify::NotifierOptions nopts;
    nopts.logger = cfg_.logger;  // M4 P1-5: redacted send failures / re-queues reach the JSON log
    notifier_ = std::make_unique<notify::TelegramNotifier>(
        cfg_.telegram_http ? cfg_.telegram_http : std::make_shared<feeds::CurlHttpClient>(),
        [this]() {
            const std::lock_guard<std::mutex> lock(tg_mu_);
            return notify::TelegramCredentials{tg_token_, tg_chat_};
        },
        nopts);
    writes_ = std::make_unique<WriteGuard>(cfg_.mutation_timeout_ms);
    dashboards_ = std::make_unique<DashboardCache>();

    engine::AccountManagerDeps d;
    d.store = store_.get();
    d.brokers = [this](BrokerType a) { return provide_broker(a); };
    d.executor = pool_->get_executor();
    d.clock = clock_;
    d.calendar = calendar_.get();
    d.marker_dir = cfg_.data_dir;
    d.on_event = [this](const engine::EngineEvent& e) { on_engine_event(e); };
    d.on_notify = [this](const std::vector<engine::EngineEvent>& evs) {
        if (!notifier_ || evs.empty() || ctx_ == nullptr) return;
        const auto id = core::parse_enum<BrokerType>(evs.front().payload.value("account_id", std::string()));
        if (!id) return;
        ctx_->notify_events(*id, evs);
    };
    // V-13: wire BrokerFactory::shutdown() so stop() halts all broker async threads & sidecar processes before lock release
    d.stop_sidecars = [this] {
        if (factory_) factory_->shutdown();
    };
    d.market_data = [this](BrokerType a) { return market_data_for(a); };
    d.quote_board = board_.get();  // M5: eval_mode = event listens to the live tape
    d.sim_quote_board = &factory_->sim_quote_board();  // D05-P1-2: isolated tape for ShioajiSim / ShioajiTwSim
    // audit P1-10: TWSE TWT48U_ALL + TPEx tpex_exright_prepost (p1_intents.py fetch_tw_ex_rights_schedule); --offline
    // never touches the network (nullopt = schedule unavailable -> an unexplained reference gap only pauses buys)
    if (cfg_.offline) {
        d.ex_rights_fetcher = [] { return std::optional<market::ExRightsSchedule>{}; };
    } else {
        d.ex_rights_fetcher = [http = market_http_] { return feeds::fetch_tw_ex_rights_schedule(*http); };
    }
    manager_ = std::make_unique<engine::AccountManager>(std::move(d));

    ctx_ = std::unique_ptr<AppContext>(new AppContext{*store_,
                                                      *auth_,
                                                      *statics_,
                                                      *manager_,
                                                      *writes_,
                                                      *clock_,
                                                      parse_allowed_hosts(cfg_.env("GRIDTRADER_ALLOWED_HOSTS")),
                                                      {},
                                                      {},
                                                      notifier_.get(),
                                                      {},
                                                      {},
                                                      dashboards_.get(),
                                                      {},
                                                      {},
                                                      {},
                                                      kbar_store_.get(),
                                                      screener_.get(),
                                                      book_hub_.get(),
                                                      {},
                                                      {},
                                                      {}});
    ctx_->existing_broker = [this](BrokerType a) -> std::shared_ptr<broker::IBroker> {
        return factory_ ? factory_->existing_broker(a) : nullptr;
    };
    ctx_->ws_send = [this](std::string text) {
        if (HttpServer* h = live_http_.load()) h->broadcast_text(std::move(text));
    };
    ctx_->revoke_all_ws = [this]() {
        if (HttpServer* h = live_http_.load()) h->close_all_ws(ws::kCloseUnauthorized);
    };
    ctx_->market_data = [this](BrokerType a) { return market_data_for(a); };
    ctx_->on_telegram_settings_changed = [this] { refresh_telegram_credentials(); };
    ctx_->monitor_running = [this] { return cfg_.monitor && monitor_started_.load() && !stopped_.load(); };  // M5-Fix P2-9
    ctx_->monitor_ticks = [this]() -> std::vector<engine::AccountTickInfo> {
        if (!cfg_.monitor || !monitor_started_.load() || stopped_.load() || !manager_) return {};
        return manager_->monitor_ticks();
    };
    ctx_->monitor_started_utc_ms = [this]() -> std::int64_t {
        return monitor_started_.load() ? monitor_started_utc_ms_.load() : 0;
    };
    router_ = std::make_unique<AppRouter>(*ctx_);
    http_->set_handlers(router_->handlers());  // M5-Fix P1-F: the port was bound first (top of this constructor)
}

AppServer::~AppServer() {
    try {
        stop();
    } catch (...) {
    }
}

feeds::MarketDataProvider* AppServer::market_data_for(BrokerType a) {
    if (a == BrokerType::ShioajiSim || a == BrokerType::ShioajiTwSim) {
        return &factory_->sim_market_data(core::market_of(a));
    }
    return &factory_->market_data(core::is_paper(a), core::market_of(a));
}

std::shared_ptr<broker::IBroker> AppServer::provide_broker(BrokerType a) {
    if (cfg_.broker_override) return cfg_.broker_override(a);
    switch (a) {
        case BrokerType::Paper:
        case BrokerType::PaperTw:
        case BrokerType::Ibkr: break;
        case BrokerType::ShioajiSim:
        case BrokerType::ShioajiLive:
        case BrokerType::ShioajiTwSim:
        case BrokerType::ShioajiTwLive: {
            bool keys = false;
            try {
                const storage::AppSettings s = store_->settings_for(a);
                keys = !core::text::py_strip(s.shioaji_api_key).empty() && !core::text::py_strip(s.shioaji_secret_key).empty();
            } catch (const std::exception& e) {
                // V-P1-09: corrupt account_settings falls back Fail-Closed to UnconfiguredShioajiBroker so live
                // actor construction, Kill Marker latch, and /api/accounts/kill-all still start!
                engine::log_event(core::LogLevel::Error, "provide_broker_settings_failed",
                                  {{"account", std::string(core::to_string(a))}, {"error", std::string(e.what())}});
                keys = false;
            }
            if (!cfg_.sidecars || !keys) {
                const std::lock_guard<std::mutex> lock(unconfigured_mu_);
                auto& slot = unconfigured_[a];
                if (!slot) slot = std::make_shared<broker::UnconfiguredShioajiBroker>(a, *market_data_for(a), *clock_);
                return slot;
            }
            break;
        }
    }
    return engine::factory_broker_provider(*factory_, *store_)(a);
}

void AppServer::refresh_telegram_credentials() {
    std::string token, chat;
    try {
        const storage::AppSettings s = store_->global_settings();
        token = s.telegram_bot_token;
        chat = s.telegram_chat_id;
    } catch (const std::exception&) {
        return;  // keep the previous credentials
    }
    const std::lock_guard<std::mutex> lock(tg_mu_);
    tg_token_ = std::move(token);
    tg_chat_ = std::move(chat);
}

// P1-05: non-blocking background sync of official TWSE holidaySchedule for current + next year (refreshes every 12h).
void AppServer::start_calendar_sync() {
    if (cfg_.offline || !market_http_ || !calendar_) return;
    {
        const std::lock_guard<std::mutex> lk(cal_mu_);
        if (cal_thread_.joinable() || cal_stop_) return;
    }
    auto http = market_http_;
    cal_thread_ = std::thread([this, http = std::move(http)] {
        while (true) {
            const int cur_year = core::to_taipei(clock_->now_utc_ms()).local.date.year;
            for (const int y : {cur_year, cur_year + 1}) {
                {
                    const std::lock_guard<std::mutex> lk(cal_mu_);
                    if (cal_stop_) return;
                }
                try {
                    if (const auto sched = feeds::fetch_twse_holiday_schedule(*http, y, 5000)) {
                        feeds::apply_twse_holiday_schedule(*calendar_, *sched);
                    }
                } catch (const std::exception& ex) {
                    engine::log_event(core::LogLevel::Warn, "twse_calendar_sync_failed",
                                      {{"year", std::to_string(y)}, {"error", std::string(ex.what())}});
                }
            }
            std::unique_lock<std::mutex> lk(cal_mu_);
            cal_cv_.wait_for(lk, std::chrono::hours(12), [this] { return cal_stop_; });
            if (cal_stop_) return;
        }
    });
}

void AppServer::stop_calendar_sync() {
    {
        const std::lock_guard<std::mutex> lk(cal_mu_);
        cal_stop_ = true;
    }
    cal_cv_.notify_all();
    if (cal_thread_.joinable()) cal_thread_.join();
}

void AppServer::on_engine_event(const engine::EngineEvent& e) {
    const std::string aid = e.payload.value("account_id", std::string());
    if (const auto id = core::parse_enum<BrokerType>(aid); id && dashboards_) dashboards_->invalidate(*id);
    HttpServer* h = live_http_.load();
    if (h == nullptr) return;
    Json m = Json::object();
    m["type"] = e.type;
    m["account_id"] = aid;
    m["data"] = e.payload;
    m["ts"] = core::format_iso_utc(clock_->now_utc_ms());
    h->broadcast_text(m.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

void AppServer::start() {
    if (started_.exchange(true)) return;
    // M4-Fix-2 P1-20 / M5-Fix P1-F: the port is already bound + listening (constructor) - a port collision failed
    // there, before any SQLite file, recovery, broker login or monitor (early connections wait in the backlog)
    manager_->start();
    if (ctx_) ctx_->refresh_all_live_configured();
    if (cfg_.seed_demo && manager_->has(BrokerType::Paper)) {
        try {
            manager_->actor(BrokerType::Paper).post_sync([](engine::EngineContext& e, engine::OrderGateway&) {
                (void)engine::seed_initial_demo_data_if_empty(e);
            });
        } catch (const std::exception& ex) {
            engine::log_event(core::LogLevel::Warn, "demo_seed_failed", {{"error", std::string(ex.what())}});
        }
    }
    // M5-Fix P2-9: serve HTTP as soon as every actor exists (recovery done) - BEFORE the broker logins and the
    // monitor: monitored_accounts() below waits on each strand behind a (possibly 60 s) login, and an emergency kill
    // must be answered at once.  Every route only needs the actors; /api/health and /api/accounts report the monitor
    // as "starting" (monitor_running) until start_monitor() returned.
    http_->start();
    live_http_.store(http_.get());
    if (quote_hub_) {
        QuotePushHub::Callbacks qcb;
        qcb.has_clients = [this]() -> bool {
            HttpServer* h = live_http_.load();
            return h != nullptr && h->ws_session_count() > 0;
        };
        qcb.send = [this](std::string text) {
            if (HttpServer* h = live_http_.load()) h->broadcast_text(std::move(text));
        };
        qcb.invalidate_stream = [this](core::Market market, bool is_live) {
            if (!dashboards_) return;
            if (market == core::Market::US) {
                dashboards_->invalidate_quotes(is_live ? BrokerType::ShioajiLive : BrokerType::ShioajiSim);
                if (cfg_.eval_mode == core::EvalMode::Event) dashboards_->invalidate_quotes(BrokerType::Paper);
            } else {
                dashboards_->invalidate_quotes(is_live ? BrokerType::ShioajiTwLive : BrokerType::ShioajiTwSim);
                if (cfg_.eval_mode == core::EvalMode::Event) dashboards_->invalidate_quotes(BrokerType::PaperTw);
            }
        };
        qcb.now_utc_ms = [this]() -> std::int64_t { return clock_ ? clock_->now_utc_ms() : 0; };
        quote_hub_->start(std::move(qcb));
    }
    if (book_hub_) {
        MarketBookHub::Callbacks bcb;
        bcb.has_clients = [this]() -> bool {
            HttpServer* h = live_http_.load();
            return h != nullptr && h->ws_session_count() > 0;
        };
        bcb.send = [this](std::string text) {
            if (HttpServer* h = live_http_.load()) h->broadcast_text(std::move(text));
        };
        bcb.now_utc_ms = [this]() -> std::int64_t { return clock_ ? clock_->now_utc_ms() : 0; };
        book_hub_->start(std::move(bcb));
    }
    // M4 P1-1: log in every Shioaji account with saved keys now (async on its strand: an offline / slow broker never
    // blocks startup; the monitor's ensure_connected keeps retrying with the broker back-off)
    start_calendar_sync();
    if (cfg_.sidecars || cfg_.broker_override) (void)manager_->connect_configured_brokers();
    if (screener_) screener_->start();
    if (cfg_.monitor) {
        engine::MonitorOptions mo;
        mo.eval_mode = cfg_.eval_mode;
        mo.interval_ms = cfg_.poll_interval_ms;
        mo.subscriptions = !cfg_.offline;
        manager_->start_monitor(mo);
        monitor_started_utc_ms_.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
        monitor_started_.store(true);
        // M4 P1-6: the startup push (notify::format_startup_html) for every monitored account
        try {
            for (const BrokerType a : manager_->monitored_accounts()) ctx_->notify_html(notify::format_startup_html(a, ctx_->label(a)));
        } catch (const std::exception& ex) {
            engine::log_event(core::LogLevel::Warn, "startup_notify_failed", {{"error", std::string(ex.what())}});
        }
    }
}

void AppServer::stop() {
    const std::lock_guard<std::mutex> lock(stop_mu_);
    if (stopped_.exchange(true)) return;
    live_http_.store(nullptr);
    stop_calendar_sync();
    if (screener_) screener_->stop();    // stop daily screener background refresher cleanly
    if (book_hub_) book_hub_->stop();    // 0a. stop & join WS orderbook pusher before HTTP / brokers tear down
    if (quote_hub_) quote_hub_->stop();  // 0b. stop & join WS quote pusher before HTTP / brokers tear down
    if (http_) http_->stop();            // 1. no new HTTP requests, in-flight handlers finish, WS clients get 1001
    if (manager_) manager_->shutdown();  // 2. monitor -> actors -> brokers -> sidecars
    if (notifier_) notifier_->stop();    // 3. Telegram worker
    if (pool_) pool_->join();            // 4. engine threads
    if (store_) {                        // 5. WAL checkpoint while this process still owns the data dir
        try {
            store_->checkpoint_all();
        } catch (const std::exception& e) {
            engine::log_event(core::LogLevel::Warn, "shutdown_checkpoint_failed", {{"error", std::string(e.what())}});
        }
    }
    // V-13: close every broker/sidecar and every SQLite handle (DataStore, KbarStore, Screener) BEFORE releasing
    // .gridtrader.lock so a rapid restart never races live handles or triggers /proc DB-holder exit code 3, while
    // keeping manager_/ctx_/store_ objects alive until ~AppServer() so post-stop() test inspectors never UAF.
    if (ctx_) {
        ctx_->screener = nullptr;
        ctx_->kbar_store = nullptr;
        ctx_->market_book = nullptr;
    }
    screener_.reset();
    kbar_store_.reset();
    {
        const std::lock_guard<std::mutex> ulk(unconfigured_mu_);
        unconfigured_.clear();
    }
    if (factory_) factory_->shutdown();
    if (store_) store_->close();
    instance_lock_.release();            // 6. M4-Fix-2 P1-20: another engine may now safely take the directory
}

std::uint16_t AppServer::port() const noexcept { return http_ ? http_->port() : 0; }

}  // namespace gt::api
