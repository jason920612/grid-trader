// GridTrader route C - M4-C2 shared route context (everything a route module of the live server may touch).
//
//   accounts   account_of(req) = main.py _resolve_account (X-Account-Id: blank / unknown -> 400; absent -> the
//              foreground account for GET, 428 for POST / PUT / PATCH / DELETE).
//   strands    read(a, fn) runs on the account strand with the 15 s read deadline (503); mutate(a, opts, fn) goes
//              through the WriteGuard (4 in flight -> 503, key in flight -> 409, 25 s -> 504, late handoff).
//   push       refresh(a) broadcasts {"type":"refresh","account_id":a[,"events":[...]]} to every WebSocket client;
//              notify_*() feed the non-blocking Telegram notifier (dropped when Telegram is not configured).
//   labels     label(a) = the account display label (settings account_label, else DEFAULT_ACCOUNT_LABELS), cached
//              like main.py _get_cached_account_label and refreshed by PUT /api/settings.
//   routes     RouteTable: "METHOD /api/x/{param}/y" patterns (one path segment per {param}); a path that matches
//              no pattern is 404 / the method mismatch of a matching pattern is 405 (Starlette routing).
#pragma once

#include "api/auth.hpp"
#include "api/req_util.hpp"
#include "api/security.hpp"
#include "api/static_files.hpp"
#include "api/write_guard.hpp"
#include "core/clock.hpp"
#include "engine/account_manager.hpp"
#include "engine/monitor.hpp"
#include "storage/data_store.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace gt::feeds {
class MarketDataProvider;
}
namespace gt::storage {
class KbarStore;
}
namespace gt::notify {
class TelegramNotifier;
}

namespace gt::api {

class DashboardCache;
class MarketBookHub;
class ScreenerService;

struct AppContext {
    storage::DataStore& store;
    AuthService& auth;
    const StaticFiles& statics;
    engine::AccountManager& manager;
    WriteGuard& writes;
    const core::IClock& clock;
    ExtraHosts extra_hosts;
    std::function<void(std::string)> ws_send;                                 // HttpServer::broadcast_text
    std::function<void()> revoke_all_ws;                                      // P1-27: close all WS sessions (4401)
    notify::TelegramNotifier* notifier{nullptr};                              // nullptr = no Telegram
    std::function<feeds::MarketDataProvider*(core::BrokerType)> market_data;  // nullptr result = offline
    std::function<void()> on_telegram_settings_changed;                       // refresh the notifier credentials
    DashboardCache* dashboards{nullptr};
    std::function<bool()> monitor_running;  // the background monitor thread is alive
    std::function<std::vector<engine::AccountTickInfo>()> monitor_ticks;  // lock-free per-account tick ages
    std::function<std::int64_t()> monitor_started_utc_ms;  // 0 if monitor not started yet
    storage::KbarStore* kbar_store{nullptr};  // persistent long K-bar history (nullptr = none)
    ScreenerService* screener{nullptr};       // Phase 2 stock universe & financial screener cache (nullptr = none)
    MarketBookHub* market_book{nullptr};      // Real-time TW L2 / US L1 order book & trade tape hub (nullptr = none)
    std::function<std::shared_ptr<broker::IBroker>(core::BrokerType)> existing_broker;  // read-only lookup, never spawns sidecar

    // ------------------------------------------------------------------------------------------------ helpers
    core::BrokerType account_of(const HttpRequest& req);
    engine::AccountActor& actor(core::BrokerType a);
    // M4-Fix-2 P1-18: the emergency kill's first layer, never waiting for the strand: the atomic in-memory latch,
    // then the fsynced kill-latch marker (a crash before the strand persists the DB flag still restarts killed;
    // the strand's ensure_persisted clears it once the flag is confirmed).  Returns false if the marker failed.
    bool latch_kill_now(core::BrokerType a) noexcept;
    Json read(core::BrokerType a, StrandFn fn, std::int64_t timeout_ms = kReadTimeoutMs);
    Json read_uncancellable(core::BrokerType a, StrandFn fn, std::int64_t timeout_ms = kReadTimeoutMs);
    Json mutate(core::BrokerType a, MutationOptions opts, StrandFn fn);

    void broadcast(const Json& msg);
    void refresh(core::BrokerType a, const std::optional<Json>& events = std::nullopt);
    void notify_events(core::BrokerType a, const std::vector<engine::EngineEvent>& evs);
    void notify_json(core::BrokerType a, const Json& event_or_list);  // dict with "event" or a list of them
    void notify_html(std::string html, bool critical = false);

    std::string label(core::BrokerType a);
    void cache_label(core::BrokerType a, const std::string& label);
    void forget_label(core::BrokerType a);
    // V-P1-8: lock-free, secret-free cache for GET /api/health live_brokers[a].configured (refreshed at startup and
    // whenever credentials change, never decrypting SecretsStore on unauthenticated health probes).
    void refresh_live_configured(core::BrokerType a) noexcept;
    void refresh_all_live_configured() noexcept;
    [[nodiscard]] bool is_live_configured(core::BrokerType a) const noexcept;

    [[nodiscard]] std::string now_iso() const;
    [[nodiscard]] std::int64_t now_ms() const { return clock.now_utc_ms(); }

    std::mutex label_mu;
    std::map<core::BrokerType, std::string> labels;
    struct ReconnectTracker {
        std::mutex mu;
        std::set<core::BrokerType> in_flight;
    };
    std::shared_ptr<ReconnectTracker> reconnect_tracker{std::make_shared<ReconnectTracker>()};
    std::array<std::atomic<bool>, 7> live_configured_{};
};

// Converts an engine exception escaping a strand command into the FastAPI answer main.py gives for it
// (ValueError -> 400 with str(exc)); HttpError passes through.  Anything else is a 500 "Internal Server Error".
HttpResponse error_response(const std::exception& e);

using RouteParams = std::map<std::string, std::string>;
using RouteHandler = std::function<HttpResponse(AppContext&, const HttpRequest&, const RouteParams&)>;

class RouteTable {
public:
    void add(std::string method, std::string pattern, RouteHandler handler);
    struct Match {
        const RouteHandler* handler{nullptr};
        RouteParams params;
        bool path_matched{false};  // some pattern matched the path (method mismatch -> 405)
    };
    [[nodiscard]] Match match(const std::string& method, const std::string& path) const;
    [[nodiscard]] std::size_t size() const noexcept { return routes_.size(); }
    [[nodiscard]] std::vector<std::string> describe() const;  // "METHOD pattern"

private:
    struct Route {
        std::string method;
        std::string pattern;
        std::vector<std::string> segments;
        RouteHandler handler;
    };
    std::vector<Route> routes_;
};

// The HTTP replay cache of an idempotent write (write_guard.hpp): a stored 2xx answer for the same key + the same
// request is replayed, the same key with another request is 409; otherwise `run` executes and a 2xx is stored.
HttpResponse with_replay(AppContext& ctx, core::BrokerType a, const std::string& key, const HttpRequest& req,
                         const std::function<HttpResponse(bool replayed)>& run, const std::string& review_digest = {});

// JSON body helpers for route responses.
inline HttpResponse ok_json(const Json& body) { return HttpResponse::json(200, body); }
std::vector<engine::EngineEvent> events_from_json(const Json& list);
Json events_to_json(const std::vector<engine::EngineEvent>& evs);

}  // namespace gt::api
