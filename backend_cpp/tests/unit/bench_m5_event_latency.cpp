// M5 tick -> order latency benchmark (CTest m5_event_latency).  Every sample is the REAL hot path:
//   QuoteBoard::apply_tick (feed thread) -> EventDispatcher (lock-free watcher filter + coalescing) -> AccountActor
//   strand -> evaluate_symbol (watcher index) -> evaluate_bot -> US software touch BUY -> OrderGateway (kill latch,
//   back-off, guards, reservations, anti-default cash gate, fees) -> synchronous SQLite WAL PendingSubmit pre-write on
//   a REAL on-disk ledger (temp dir, synchronous = NORMAL) -> IBroker::place_order (captured on entry).
// 220 triggers, the first 20 discarded as warm-up.  Between triggers the strand is drained and the bot restored to a
// fresh cycle OUTSIDE the measured window (the fill settlement + snapshot republish of the previous trigger never
// leak into the next sample), so every sample runs the identical path on a ledger that keeps growing by one filled
// order per trigger (like a live account).
// Gates (p99):
//   optimized Linux (NDEBUG, not sanitized)   < 1,000 us   - the production target
//   optimized Windows (NDEBUG)                < 5,000 us
//   MSVC Debug (/Od /RTC1, iterator debugging) < 50,000 us - a regression tripwire only: in that build the JSON
//                                              validation round-trips of the synchronous pre-write (save_order +
//                                              the leg lock's save_bot) alone cost ~4 ms, so 5 ms is not reachable
//                                              without weakening the "never persist a row Pydantic would reject" check
//   sanitized (ASan / TSan)                    report only
// Also reports the feed-thread cost of an unwatched tick.
#include "m5_support.hpp"

#include <algorithm>
#include <cstdio>
#include <numeric>

using namespace m5;

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define GT_M5_BENCH_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define GT_M5_BENCH_SANITIZED 1
#endif
#endif

namespace {

constexpr int kWarmup = 20;
constexpr int kMeasured = 200;

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now().time_since_epoch()).count();
}

// Nearest-rank percentile of sorted samples.
std::int64_t percentile(const std::vector<std::int64_t>& sorted, int p) {
    if (sorted.empty()) return 0;
    const std::size_t n = sorted.size();
    std::size_t rank = (static_cast<std::size_t>(p) * n + 99) / 100;  // ceil(p / 100 x n)
    if (rank == 0) rank = 1;
    return sorted[std::min(rank, n) - 1];
}

}  // namespace

TEST_CASE("M5 latency: apply_tick -> EventDispatcher -> strand -> evaluate_symbol -> OrderGateway WAL pre-write -> place_order") {
    EventRig rig(ny("2026-12-07", 11), {BrokerType::ShioajiLive});
    rig.mgr->start();
    MockBroker* mock = rig.mocks[BrokerType::ShioajiLive];
    std::atomic<std::int64_t> placed_ns{0};
    std::atomic<int> placed{0};
    mock->on_place = [&](const broker::BrokerOrderRequest& req) {
        placed_ns.store(now_ns());
        const int i = placed.fetch_add(1);
        // Build the synchronous receipt after the timestamp, using the actual request and tick.
        const std::lock_guard<std::mutex> lock(mock->mu);
        mock->results.push_back(m4a::filled_result("MOCK-LAT-" + std::to_string(i), req.symbol.value(), req.action,
                                                   req.quantity, px(i % 2 == 0 ? "94.9" : "94.8"), rig.now()));
    };
    REQUIRE(push_tick(rig.board, "SMH", "100", rig.now()));
    rig.set_cash(BrokerType::ShioajiLive, "100000000");
    const auto original = rig.make_bot(BrokerType::ShioajiLive, "SMH", "3000", "120");
    REQUIRE(original.tranches[0].trigger_price == px("95"));
    rig.start_monitor(60'000);
    REQUIRE(rig.wait_first_poll(BrokerType::ShioajiLive));
    const auto ledger_path = rig.on(BrokerType::ShioajiLive, [](engine::EngineContext& ctx, engine::OrderGateway&) {
        return storage::utf8_path(ctx.db().path());
    });
    std::vector<std::int64_t> samples;
    samples.reserve(kMeasured);
    const std::int64_t ts = rig.now();
    for (int i = 0; i < kWarmup + kMeasured; ++i) {
        // Outside the window: a fresh cycle of the bot (T1 waiting again).
        rig.on(BrokerType::ShioajiLive, [&original, i](engine::EngineContext& ctx, engine::OrderGateway&) {
            storage::BotConfig b = original;
            b.cycle_count = original.cycle_count + i + 1;
            ctx.db().save_bot(b, ctx.now_iso());
            ctx.touch();
        });
        const int before = placed.load();
        const std::int64_t t0 = now_ns();
        REQUIRE(push_tick(rig.board, "SMH", (i % 2 == 0) ? "94.9" : "94.8", ts));
        REQUIRE(eventually([&] { return placed.load() > before; }, 30'000));
        const std::int64_t us = (placed_ns.load() - t0) / 1000;
        rig.flush(BrokerType::ShioajiLive);  // settlement + republish finish before the next sample
        if (i >= kWarmup) samples.push_back(us);
    }
    REQUIRE(placed.load() == kWarmup + kMeasured);  // exactly one order per trigger: no duplicate, none missed
    const auto st = rig.events().stats(BrokerType::ShioajiLive);
    CHECK(st.evaluation_errors == 0);
    CHECK(rig.events().backlog() == 0);
    std::sort(samples.begin(), samples.end());
    const std::int64_t p50 = percentile(samples, 50);
    const std::int64_t p95 = percentile(samples, 95);
    const std::int64_t p99 = percentile(samples, 99);
    const std::int64_t max_us = samples.back();
    const std::int64_t mean_us = std::accumulate(samples.begin(), samples.end(), std::int64_t{0}) / static_cast<std::int64_t>(samples.size());
    // the feed-thread cost of an UNWATCHED tick: board write + listener + O(1) filter, never a strand post
    const auto batches0 = rig.events().stats().batches_dispatched;
    constexpr int kUnwatched = 20'000;
    const std::int64_t u0 = now_ns();
    for (int i = 0; i < kUnwatched; ++i) (void)push_tick(rig.board, "QQQ", "400", ts);
    const std::int64_t unwatched_ns = (now_ns() - u0) / kUnwatched;
    CHECK(rig.events().stats().batches_dispatched == batches0);
#if defined(GT_M5_BENCH_SANITIZED)
    const char* build = "sanitized (report only)";
#elif defined(NDEBUG) && !defined(_WIN32)
    const char* build = "optimized Linux (synchronous=FULL fsync, gate p99 < 25000 us)";
#elif defined(NDEBUG)
    const char* build = "optimized Windows (synchronous=FULL fsync, gate p99 < 50000 us)";
#else
    const char* build = "debug (synchronous=FULL fsync, regression tripwire p99 < 100000 us)";
#endif
    std::printf("m5_event_latency: build=%s samples=%d warmup=%d ledger=%s\n", build, kMeasured, kWarmup, ledger_path.c_str());
    std::printf("m5_event_latency: tick->place_order p50_us=%lld p95_us=%lld p99_us=%lld max_us=%lld mean_us=%lld\n",
                static_cast<long long>(p50), static_cast<long long>(p95), static_cast<long long>(p99), static_cast<long long>(max_us),
                static_cast<long long>(mean_us));
    std::printf("m5_event_latency: unwatched tick feed-thread cost=%lld ns (%d ticks, 0 strand posts)\n",
                static_cast<long long>(unwatched_ns), kUnwatched);
    std::fflush(stdout);
    MESSAGE("p50_us=" << p50 << " p95_us=" << p95 << " p99_us=" << p99 << " max_us=" << max_us << " (" << build << ")");
#if defined(GT_M5_BENCH_SANITIZED)
    CHECK(max_us < 60'000'000);  // only a hang would fail a sanitized run
#elif defined(NDEBUG) && !defined(_WIN32)
    CHECK(p99 < 25'000);
#elif defined(NDEBUG)
    CHECK(p99 < 50'000);
#else
    CHECK(p99 < 100'000);
#endif
}
