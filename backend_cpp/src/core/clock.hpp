// GridTrader route C - injectable clocks.  Engine code never reads the system clock directly: it receives an
// IClock&, so every test can drive time deterministically with ManualClock.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace gt::core {

class IClock {
public:
    virtual ~IClock() = default;
    // Milliseconds since the Unix epoch (UTC wall clock; may jump with NTP adjustments).
    [[nodiscard]] virtual std::int64_t now_utc_ms() const = 0;
    // Monotonic milliseconds (arbitrary origin, never goes backwards): use for timeouts / ages.
    [[nodiscard]] virtual std::int64_t now_mono_ms() const = 0;

protected:
    IClock() = default;
    IClock(const IClock&) = default;
    IClock& operator=(const IClock&) = default;
};

class SystemClock final : public IClock {
public:
    [[nodiscard]] std::int64_t now_utc_ms() const override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }
    [[nodiscard]] std::int64_t now_mono_ms() const override {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }
};

// Thread-safe manual clock: time only moves when a test says so.
class ManualClock final : public IClock {
public:
    explicit ManualClock(std::int64_t utc_ms = 0, std::int64_t mono_ms = 0) noexcept : utc_(utc_ms), mono_(mono_ms) {}
    [[nodiscard]] std::int64_t now_utc_ms() const override { return utc_.load(std::memory_order_acquire); }
    [[nodiscard]] std::int64_t now_mono_ms() const override { return mono_.load(std::memory_order_acquire); }
    // Advances both clocks by `ms` (>= 0; negative values are ignored: monotonic time never goes back).
    void advance_ms(std::int64_t ms) noexcept {
        if (ms <= 0) return;
        utc_.fetch_add(ms, std::memory_order_acq_rel);
        mono_.fetch_add(ms, std::memory_order_acq_rel);
    }
    // Wall-clock jump (e.g. an NTP correction); the monotonic clock is unaffected.
    void set_utc_ms(std::int64_t utc_ms) noexcept { utc_.store(utc_ms, std::memory_order_release); }

private:
    std::atomic<std::int64_t> utc_;
    std::atomic<std::int64_t> mono_;
};

}  // namespace gt::core
