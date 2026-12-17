// GridTrader route C - ADR 0003 order-report event_id deduplication and sequence-gap detector.
//
// Hardened per audit P1-09 & P2-03:
//   - Independent tracking per (stream, reset_token) epoch (never silently overwrites another reset epoch).
//   - Strict cardinality and byte bounds (<= 50,000 IDs, <= 4 MiB retained IDs, <= 64 tracked epochs, <= 64 missing
//     entries per epoch).  Overflow invalidates continuity so authoritative recovery runs.
//   - Monotonic gap_generation() watermark so gap clearance only acknowledges gaps observed BEFORE authoritative sync.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gt::broker::native {

struct ParsedEventId {
    std::string stream;
    std::string reset_token;
    std::string seq_canonical;
};

enum class ReportIdOutcome : std::uint8_t {
    Untrackable,
    Duplicate,
    ExactOnly,
    Baseline,
    InOrder,
    GapOpened,
    LateFill,
};

[[nodiscard]] std::optional<std::string> canonical_uint_decimal(std::string_view digits);
[[nodiscard]] int compare_uint_decimal(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] std::string add_one_uint_decimal(std::string_view a);
[[nodiscard]] std::optional<ParsedEventId> parse_v1_event_id(std::string_view event_id);

class NativeReportIdentity {
public:
    static constexpr std::int64_t kGapGraceMs = 1'500;
    static constexpr std::int64_t kMinGapHealthIntervalMs = 3'000;
    static constexpr std::size_t kMaxSeenIds = 50'000;
    static constexpr std::size_t kMaxSeenBytes = std::size_t{4} << 20U;
    static constexpr std::size_t kMaxEpochs = 64;
    static constexpr std::size_t kMaxIdLen = 512;

    explicit NativeReportIdentity(std::int64_t gap_grace_ms = kGapGraceMs) : gap_grace_ms_(gap_grace_ms) {}

    void reset();
    [[nodiscard]] ReportIdOutcome observe(std::string_view event_id, std::int64_t now_mono_ms);

    [[nodiscard]] std::vector<std::string> poll_expired_gaps(std::int64_t now_mono_ms);
    [[nodiscard]] std::uint64_t gap_watermark() const noexcept { return gap_watermark_; }
    // Acknowledges gaps ONLY up to `acked_watermark` (new gaps arriving during async recovery remain open!).
    void acknowledge_recovery(std::uint64_t acked_watermark);
    void mark_degraded() noexcept {
        degraded_ = true;
        ++gap_watermark_;
    }
    void clear_gaps();

    [[nodiscard]] bool has_open_gaps() const noexcept;
    [[nodiscard]] bool continuity_degraded() const noexcept { return degraded_ || has_open_gaps(); }
    [[nodiscard]] std::size_t seen_count() const noexcept { return seen_set_.size(); }

private:
    struct EpochState {
        std::string highest_seq;
        std::set<std::string> missing_seqs;
        bool coarse_gap{false};
        std::int64_t gap_deadline_mono{0};
        std::uint64_t gap_opened_watermark{0};
    };

    void remember_id(const std::string& id);

    std::int64_t gap_grace_ms_{kGapGraceMs};
    std::int64_t last_health_trigger_mono_{0};
    std::uint64_t gap_watermark_{0};
    bool degraded_{false};
    std::size_t seen_bytes_{0};
    std::unordered_set<std::string> seen_set_;
    std::deque<std::string> seen_fifo_;
    std::map<std::pair<std::string, std::string>, EpochState> epochs_;
};

}  // namespace gt::broker::native
