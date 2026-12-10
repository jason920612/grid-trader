// GridTrader route C - Phase 2 background screener cache service (owns ScreenerStore + daily background refresher).
// Runs completely outside trading strands so live quote streaming & order execution have zero latency impact.
#pragma once

#include "core/clock.hpp"
#include "market/feeds/http_client.hpp"
#include "storage/screener_store.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace gt::api {

struct ScreenerMetaView {
    std::string last_refresh;
    std::string last_error;
    std::int64_t count{0};
    bool refreshing{false};
};

struct RefreshTriggerResult {
    bool started{false};
    std::string message;
    ScreenerMetaView meta;
};

class ScreenerService {
public:
    ScreenerService(std::filesystem::path db_path, std::shared_ptr<feeds::IHttpClient> http, const core::IClock& clock,
                    bool offline);
    ~ScreenerService();
    ScreenerService(const ScreenerService&) = delete;
    ScreenerService& operator=(const ScreenerService&) = delete;

    void start();  // starts background daily refresh worker (no-op when offline)
    void stop();   // idempotent clean shutdown + WAL checkpoint

    [[nodiscard]] storage::ScreenerPage query(const storage::ScreenerQuery& q) { return store_.query(q); }
    [[nodiscard]] std::vector<storage::ScreenerSectorCount> list_sectors(core::Market m) { return store_.list_sectors(m); }
    [[nodiscard]] std::optional<storage::ScreenerStock> find_one(core::Market m, const std::string& sym) {
        return store_.find_one(m, sym);
    }
    [[nodiscard]] ScreenerMetaView meta(core::Market m);
    RefreshTriggerResult trigger_refresh(core::Market m);

    // Synchronous single-market refresh (exposed for deterministic unit tests with MockHttpClient).
    bool refresh_sync(core::Market m);

private:
    void worker_loop();
    [[nodiscard]] bool is_stale(core::Market m);

    storage::ScreenerStore store_;
    std::shared_ptr<feeds::IHttpClient> http_;
    const core::IClock& clock_;
    bool offline_{false};

    std::atomic<bool> stop_{false};
    std::atomic<bool> refreshing_us_{false};
    std::atomic<bool> refreshing_tw_{false};

    std::mutex mu_;
    std::condition_variable cv_;
    bool req_us_{false};
    bool req_tw_{false};
    std::int64_t last_manual_us_mono_{0};
    std::int64_t last_manual_tw_mono_{0};
    std::int64_t last_manual_any_mono_{0};
    int fail_streak_us_{0};
    int fail_streak_tw_{0};
    std::vector<std::int64_t> manual_history_mono_;
    bool started_{false};
    std::thread worker_;
};

}  // namespace gt::api
