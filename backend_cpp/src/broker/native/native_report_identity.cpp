// GridTrader route C - ADR 0003 order-report event_id deduplication and gap detector (see native_report_identity.hpp).
#include "broker/native/native_report_identity.hpp"

namespace gt::broker::native {

std::optional<std::string> canonical_uint_decimal(std::string_view digits) {
    if (digits.empty() || digits.size() > NativeReportIdentity::kMaxIdLen) return std::nullopt;
    for (const char c : digits) {
        if (c < '0' || c > '9') return std::nullopt;
    }
    std::size_t first = 0;
    while (first + 1 < digits.size() && digits[first] == '0') ++first;
    return std::string(digits.substr(first));
}

int compare_uint_decimal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
    const int cmp = a.compare(b);
    return cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
}

std::string add_one_uint_decimal(std::string_view a) {
    std::string out(a);
    for (std::size_t i = out.size(); i > 0; --i) {
        if (out[i - 1] < '9') {
            out[i - 1] = static_cast<char>(out[i - 1] + 1);
            return out;
        }
        out[i - 1] = '0';
    }
    out.insert(out.begin(), '1');
    return out;
}

std::optional<ParsedEventId> parse_v1_event_id(std::string_view event_id) {
    constexpr std::string_view kPrefix = "v1:";
    if (event_id.size() <= kPrefix.size() || event_id.size() > NativeReportIdentity::kMaxIdLen ||
        event_id.compare(0, kPrefix.size(), kPrefix) != 0) {
        return std::nullopt;
    }
    const std::string_view body = event_id.substr(kPrefix.size());
    const std::size_t last_colon = body.rfind(':');
    if (last_colon == std::string_view::npos || last_colon == 0) return std::nullopt;
    const std::size_t prev_colon = body.rfind(':', last_colon - 1);
    if (prev_colon == std::string_view::npos || prev_colon == 0) return std::nullopt;
    const std::string_view stream = body.substr(0, prev_colon);
    const std::string_view reset = body.substr(prev_colon + 1, last_colon - prev_colon - 1);
    const std::string_view seq_raw = body.substr(last_colon + 1);
    if (stream.empty() || reset.empty()) return std::nullopt;
    const auto seq = canonical_uint_decimal(seq_raw);
    if (!seq) return std::nullopt;
    return ParsedEventId{std::string(stream), std::string(reset), *seq};
}

void NativeReportIdentity::reset() {
    seen_set_.clear();
    seen_fifo_.clear();
    seen_bytes_ = 0;
    epochs_.clear();
    last_health_trigger_mono_ = 0;
    gap_watermark_ = 0;
    degraded_ = false;
}

void NativeReportIdentity::remember_id(const std::string& id) {
    if (seen_set_.insert(id).second) {
        seen_fifo_.push_back(id);
        seen_bytes_ += id.size();
        while (seen_fifo_.size() > kMaxSeenIds || seen_bytes_ > kMaxSeenBytes) {
            const std::size_t sz = seen_fifo_.front().size();
            seen_set_.erase(seen_fifo_.front());
            seen_fifo_.pop_front();
            seen_bytes_ = seen_bytes_ >= sz ? (seen_bytes_ - sz) : 0;
        }
    }
}

ReportIdOutcome NativeReportIdentity::observe(std::string_view event_id, std::int64_t now_mono_ms) {
    if (event_id.empty()) {
        degraded_ = true;
        ++gap_watermark_;
        return ReportIdOutcome::Untrackable;
    }
    if (event_id.size() > kMaxIdLen) {
        degraded_ = true;
        ++gap_watermark_;
        return ReportIdOutcome::Untrackable;
    }
    const std::string exact(event_id);
    if (seen_set_.count(exact) != 0) return ReportIdOutcome::Duplicate;
    remember_id(exact);

    const auto parsed = parse_v1_event_id(event_id);
    if (!parsed) {
        degraded_ = true;
        ++gap_watermark_;
        return ReportIdOutcome::ExactOnly;
    }

    const auto key = std::make_pair(parsed->stream, parsed->reset_token);
    auto it = epochs_.find(key);
    if (it == epochs_.end()) {
        if (epochs_.size() >= kMaxEpochs) {
            epochs_.erase(epochs_.begin());
            degraded_ = true;
            ++gap_watermark_;
        }
        EpochState st;
        st.highest_seq = parsed->seq_canonical;
        epochs_[key] = std::move(st);
        return ReportIdOutcome::Baseline;
    }

    EpochState& st = it->second;
    const std::string expected_next = add_one_uint_decimal(st.highest_seq);
    const int cmp_next = compare_uint_decimal(parsed->seq_canonical, expected_next);
    if (cmp_next == 0) {
        st.highest_seq = parsed->seq_canonical;
        return ReportIdOutcome::InOrder;
    }
    if (cmp_next > 0) {
        std::string cur = expected_next;
        int tracked = 0;
        while (compare_uint_decimal(cur, parsed->seq_canonical) < 0 && tracked < 64 && st.missing_seqs.size() < 64) {
            st.missing_seqs.insert(cur);
            cur = add_one_uint_decimal(cur);
            ++tracked;
        }
        if (compare_uint_decimal(cur, parsed->seq_canonical) < 0) st.coarse_gap = true;
        if (st.gap_deadline_mono == 0) st.gap_deadline_mono = now_mono_ms + gap_grace_ms_;
        st.gap_opened_watermark = ++gap_watermark_;
        st.highest_seq = parsed->seq_canonical;
        return ReportIdOutcome::GapOpened;
    }

    st.missing_seqs.erase(parsed->seq_canonical);
    if (st.missing_seqs.empty() && !st.coarse_gap) {
        st.gap_deadline_mono = 0;
        st.gap_opened_watermark = 0;
    }
    return ReportIdOutcome::LateFill;
}

std::vector<std::string> NativeReportIdentity::poll_expired_gaps(std::int64_t now_mono_ms) {
    std::vector<std::string> expired;
    for (const auto& [key, st] : epochs_) {
        if ((st.coarse_gap || !st.missing_seqs.empty()) && st.gap_deadline_mono > 0 && now_mono_ms >= st.gap_deadline_mono) {
            expired.push_back(key.first + ":" + key.second);
        }
    }
    if (expired.empty()) return {};
    if (last_health_trigger_mono_ > 0 && now_mono_ms - last_health_trigger_mono_ < kMinGapHealthIntervalMs) return {};
    last_health_trigger_mono_ = now_mono_ms;
    return expired;
}

void NativeReportIdentity::acknowledge_recovery(std::uint64_t acked_watermark) {
    for (auto& [key, st] : epochs_) {
        if (st.gap_opened_watermark > 0 && st.gap_opened_watermark <= acked_watermark) {
            st.missing_seqs.clear();
            st.coarse_gap = false;
            st.gap_deadline_mono = 0;
            st.gap_opened_watermark = 0;
        }
    }
    if (gap_watermark_ <= acked_watermark) degraded_ = false;
}

void NativeReportIdentity::clear_gaps() { acknowledge_recovery(gap_watermark_); }

bool NativeReportIdentity::has_open_gaps() const noexcept {
    for (const auto& [key, st] : epochs_) {
        if (st.coarse_gap || !st.missing_seqs.empty()) return true;
    }
    return false;
}

}  // namespace gt::broker::native
