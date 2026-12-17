// GridTrader route C - M4-C2 the live server: one object owning every long-lived service of gridtrader_cpp.
//
//   storage    DataStore (config DB + 7 ledgers + secrets), the long K-bar cache (KbarStore)
//   brokers    BrokerFactory (paper / IBKR stub / Shioaji on per-tier sidecars) - a Shioaji account without API keys
//              (or --no-sidecars) gets UnconfiguredShioajiBroker, so no sidecar process starts until keys exist;
//              --offline runs every MarketDataProvider without network (static catalog quotes, synthetic K-bars)
//   engine     AccountManager (7 isolated actors on an asio thread pool) + Monitor (Poll10s / Event).  M5 Event: the
//              QuoteBoard below feeds the coalescing EventDispatcher (sub-millisecond tick -> strand evaluation) while
//              the poll cycle keeps running as the safety net; paper brokers then also price from fresh tape trades.
//   push       every engine event -> WebSocket /ws {"type","account_id","data","ts"} (+ dashboard cache invalidation)
//              and the non-blocking TelegramNotifier; HTTP mutations broadcast {"type":"refresh",...}
//   http       HttpServer (Asio + llhttp + RFC 6455) running AppRouter (54 REST routes, /ws, SPA)
//   instance   (M4-Fix-2 P1-20) the constructor takes the exclusive <data_dir>/.gridtrader.lock BEFORE opening any
//              ledger: a second engine on the same data dir throws storage::InstanceLockBusy with no side effect.
//              M5-Fix P1-F: so does a data dir whose DB another process (the Python backend) holds open; then the
//              constructor binds + listens on the HTTP port BEFORE the DataStore opens or creates any SQLite file
//              (a port conflict throws std::system_error from the constructor with the data dir untouched).
//   startup    start(): recovery of every account, then (M5-Fix P2-9) accept connections, THEN the broker logins and
//              the monitor - a slow login never delays an emergency kill; until the monitor runs /api/health reports
//              it "starting".
//   shutdown   stop(): HTTP (no new requests) -> Monitor -> AccountManager (actors, brokers, sidecars) ->
//              Telegram worker -> engine threads -> WAL checkpoint -> instance lock released.  Idempotent; the
//              destructor calls it.
#pragma once

#include "api/app_context.hpp"
#include "api/app_router.hpp"
#include "api/dashboard_live.hpp"
#include "api/http_server.hpp"
#include "api/market_book_hub.hpp"
#include "api/quote_push_hub.hpp"
#include "api/screener_service.hpp"
#include "api/static_files.hpp"
#include "broker/shioaji_transport.hpp"
#include "core/clock.hpp"
#include "core/enums.hpp"
#include "core/log.hpp"
#include "engine/account_manager.hpp"
#include "market/feeds/http_client.hpp"
#include "storage/instance_lock.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace asio {
class thread_pool;
}
namespace gt::broker {
class BrokerFactory;
}
namespace gt::market {
class QuoteBoard;
class TwseCalendarRegistry;
}
namespace gt::notify {
class TelegramNotifier;
}

namespace gt::api {

struct AppServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8000;  // 0 = ephemeral (tests / parity)
    std::filesystem::path data_dir = "data";
    std::optional<std::filesystem::path> static_dir;  // frontend/dist
    std::filesystem::path sidecar_dir;                // broker_sidecar/ (sidecar.py)
    std::filesystem::path python_bin;                 // interpreter of the sidecars
    broker::ShioajiTransportKind shioaji_transport{broker::ShioajiTransportKind::Python};
    std::filesystem::path shioaji_bin;                // official standalone Rust shioaji binary (--shioaji-transport=http)
    core::EvalMode eval_mode{core::EvalMode::Poll10s};
    std::int64_t poll_interval_ms{10'000};
    bool monitor{true};
    bool offline{false};
    bool sidecars{true};
    bool seed_demo{true};
    int http_workers{32};
    int engine_threads{4};
    std::int64_t mutation_timeout_ms{kMutationTimeoutMs};
    std::int64_t quote_push_interval_ms{250};  // coalesced WS quote push window (ms)
    // test seams
    engine::BrokerProvider broker_override;               // every account's broker (tests)
    std::shared_ptr<feeds::IHttpClient> market_http;      // default: CurlHttpClient
    std::shared_ptr<feeds::IHttpClient> telegram_http;    // default: CurlHttpClient
    const core::IClock* clock{nullptr};                   // default: the system clock
    std::shared_ptr<const core::Logger> logger;           // M4 P1-5: Telegram worker log (server_main: JSON stderr)
    storage::EnvLookup env = storage::process_env();
};

class AppServer {
public:
    explicit AppServer(AppServerConfig cfg);
    ~AppServer();
    AppServer(const AppServer&) = delete;
    AppServer& operator=(const AppServer&) = delete;

    void start();  // recovery of every account, serve HTTP (port bound already), broker logins, monitor (when enabled)
    void stop();
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] bool static_enabled() const noexcept { return statics_->enabled(); }

    AppContext& context() noexcept { return *ctx_; }
    engine::AccountManager& manager() noexcept { return *manager_; }
    WriteGuard& write_guard() noexcept { return *writes_; }
    HttpServer& http() noexcept { return *http_; }
    [[nodiscard]] const RouteTable& routes() const noexcept { return router_->routes(); }
    notify::TelegramNotifier* notifier() noexcept { return notifier_.get(); }
    // M5: the shared real-trade tape (broker streams write it; --eval-mode event listens to it).
    market::QuoteBoard& quote_board() noexcept { return *board_; }
    [[nodiscard]] core::EvalMode eval_mode() const noexcept { return cfg_.eval_mode; }
    [[nodiscard]] QuotePushHub* quote_push_hub() noexcept { return quote_hub_.get(); }
    [[nodiscard]] MarketBookHub* market_book_hub() noexcept { return book_hub_.get(); }

private:
    std::shared_ptr<broker::IBroker> provide_broker(core::BrokerType a);
    feeds::MarketDataProvider* market_data_for(core::BrokerType a);
    void on_engine_event(const engine::EngineEvent& e);
    void refresh_telegram_credentials();
    void start_calendar_sync();
    void stop_calendar_sync();

    AppServerConfig cfg_;
    storage::InstanceLock instance_lock_;  // M4-Fix-2 P1-20: taken before ANY other member touches data_dir
    std::unique_ptr<core::SystemClock> system_clock_;
    const core::IClock* clock_{nullptr};
    std::unique_ptr<storage::DataStore> store_;
    std::unique_ptr<AuthService> auth_;
    std::unique_ptr<StaticFiles> statics_;
    std::unique_ptr<market::TwseCalendarRegistry> calendar_;
    std::unique_ptr<storage::KbarStore> kbar_store_;
    std::unique_ptr<ScreenerService> screener_;
    std::unique_ptr<market::QuoteBoard> board_;
    std::shared_ptr<QuotePushHub> quote_hub_;
    std::shared_ptr<MarketBookHub> book_hub_;
    std::shared_ptr<feeds::IHttpClient> market_http_;
    std::unique_ptr<broker::BrokerFactory> factory_;
    std::mutex unconfigured_mu_;
    std::map<core::BrokerType, std::shared_ptr<broker::IBroker>> unconfigured_;
    std::unique_ptr<asio::thread_pool> pool_;
    std::mutex tg_mu_;
    std::string tg_token_;
    std::string tg_chat_;
    std::unique_ptr<notify::TelegramNotifier> notifier_;
    std::unique_ptr<WriteGuard> writes_;
    std::unique_ptr<DashboardCache> dashboards_;
    std::unique_ptr<engine::AccountManager> manager_;
    std::unique_ptr<AppContext> ctx_;
    std::unique_ptr<AppRouter> router_;
    std::unique_ptr<HttpServer> http_;
    std::atomic<HttpServer*> live_http_{nullptr};
    std::atomic<bool> started_{false};
    std::atomic<bool> monitor_started_{false};  // M5-Fix P2-9: HTTP serves before the monitor starts
    std::atomic<std::int64_t> monitor_started_utc_ms_{0};
    std::atomic<bool> stopped_{false};
    std::mutex stop_mu_;
    std::mutex cal_mu_;
    std::condition_variable cal_cv_;
    bool cal_stop_{false};
    std::thread cal_thread_;
};

}  // namespace gt::api
