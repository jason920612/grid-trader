// GridTrader route C - incremental SSE client & v1.8.1 event normalizers (see native_sse.hpp).
#include "broker/native/native_sse.hpp"

#include "broker/shioaji_common.hpp"
#include "core/civil_time.hpp"
#include "core/crypto.hpp"
#include "core/text.hpp"
#include "market/feeds/feed_json_parse.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <memory>

#include <curl/curl.h>

namespace gt::broker::native {
namespace {

struct EasyCloser {
    void operator()(CURL* h) const noexcept { curl_easy_cleanup(h); }
};
struct MultiCloser {
    void operator()(CURLM* m) const noexcept { curl_multi_cleanup(m); }
};
struct SlistCloser {
    void operator()(curl_slist* s) const noexcept { curl_slist_free_all(s); }
};

template <class T>
bool setopt_ok(CURL* h, CURLoption opt, T val) noexcept {
    return curl_easy_setopt(h, opt, val) == CURLE_OK;
}

bool iequals_prefix(std::string_view line, std::string_view prefix) noexcept {
    if (line.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        char c = line[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != prefix[i]) return false;
    }
    return true;
}

std::string_view trim_hdr(std::string_view val) noexcept {
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
    while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ' || val.back() == '\t')) {
        val.remove_suffix(1);
    }
    return val;
}

bool has_tz_offset(std::string_view s) noexcept {
    if (s.empty()) return false;
    if (s.back() == 'Z' || s.back() == 'z') return true;
    const std::size_t tpos = s.find_first_of("T ");
    if (tpos == std::string_view::npos) return false;
    const std::string_view tail = s.substr(tpos + 1);
    return tail.find('+') != std::string_view::npos || tail.find('-') != std::string_view::npos;
}

std::string format_tw_iso_from_str(std::string_view raw) {
    const std::string_view s = core::text::py_strip(raw);
    if (s.empty()) return {};
    if (has_tz_offset(s)) return std::string(s);
    if (const auto utc = core::parse_iso8601_utc_ms(s, core::NaiveTz::Taipei)) {
        std::string out(s);
        for (char& ch : out) {
            if (ch == ' ') ch = 'T';
        }
        out += "+08:00";
        if (core::parse_iso8601_utc_ms(out, core::NaiveTz::RejectNaive)) return out;
        return core::format_iso_utc(*utc);
    }
    return {};
}

// Strict US SSE microsecond field decoder (P1-17: no multi-unit guessing).
void normalize_us_micros_field(FeedJson& obj, const char* key, const char* us_key) {
    if (!obj.is_object()) return;
    const auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) return;
    if (const auto raw_us = strict_json_int64(*it)) {
        const std::string iso = format_us_micros_iso_utc(*raw_us);
        if (!iso.empty()) {
            *it = iso;
            if (us_key != nullptr) obj[us_key] = *raw_us;
        } else {
            *it = nullptr;  // out-of-range integer timestamp rejected fail-closed
        }
    } else if (it->is_string()) {
        // Accept only explicit-offset ISO strings if server already formatted as ISO; reject naive/garbage.
        const std::string& s = it->get_ref<const std::string&>();
        if (!core::parse_iso8601_utc_ms(s, core::NaiveTz::RejectNaive)) *it = nullptr;
    } else {
        *it = nullptr;
    }
}

bool append_slist_checked(curl_slist*& list, const char* header) noexcept {
    curl_slist* next = curl_slist_append(list, header);
    if (next == nullptr) return false;
    list = next;
    return true;
}

int parse_http_status_line(std::string_view line) noexcept {
    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos) return 0;
    std::size_t pos = sp1 + 1;
    while (pos < line.size() && line[pos] == ' ') ++pos;
    if (pos + 3 > line.size()) return 0;
    int code = 0;
    const auto r = std::from_chars(line.data() + pos, line.data() + pos + 3, code);
    if (r.ec != std::errc() || r.ptr != line.data() + pos + 3) return 0;
    if (pos + 3 < line.size() && line[pos + 3] != ' ' && line[pos + 3] != '\r' && line[pos + 3] != '\n') return 0;
    return code;
}

std::string extract_exact_mime_type(std::string_view content_type) {
    const std::size_t semi = content_type.find(';');
    const std::string_view media = trim_hdr(semi == std::string_view::npos ? content_type : content_type.substr(0, semi));
    return core::text::ascii_lower(media);
}

struct SseStreamState {
    std::string line_buf;
    std::string event_name;
    std::string data_buf;
    int http_status{0};
    std::string header_instance_id;
    int instance_header_count{0};
    std::string content_type_mime;
    bool headers_done{false};
    bool headers_valid{false};
    bool instance_mismatch{false};
    bool frame_overflow{false};
    std::string expected_instance_id;
    std::function<void(std::string_view, std::string_view)> on_frame;
    std::function<void(std::string_view)> on_instance_mismatch;
    std::function<void()> on_overflow;
};

std::size_t sse_header_cb(char* ptr, std::size_t size, std::size_t nmemb, void* user) {
    const std::size_t total = size * nmemb;
    auto* st = static_cast<SseStreamState*>(user);
    const std::string_view line(ptr, total);
    if (iequals_prefix(line, "http/")) {
        st->http_status = parse_http_status_line(line);
        st->header_instance_id.clear();
        st->instance_header_count = 0;
        st->content_type_mime.clear();
        st->headers_done = false;
        st->headers_valid = false;
        return total;
    }
    constexpr std::string_view kInstHdr = "x-shioaji-instance:";
    constexpr std::string_view kCtHdr = "content-type:";
    if (iequals_prefix(line, kInstHdr)) {
        const std::string_view val = trim_hdr(line.substr(kInstHdr.size()));
        ++st->instance_header_count;
        if (!val.empty() && val.size() <= 128) {
            if (st->instance_header_count == 1) st->header_instance_id.assign(val);
            else if (st->header_instance_id != val) st->header_instance_id.clear();
        } else {
            st->header_instance_id.clear();
        }
    } else if (iequals_prefix(line, kCtHdr)) {
        const std::string_view val = trim_hdr(line.substr(kCtHdr.size()));
        if (val.size() <= 256) st->content_type_mime = extract_exact_mime_type(val);
    } else if (line == "\r\n" || line == "\n") {
        // Ignore 1xx informational headers until the final HTTP response header block arrives.
        if (st->http_status >= 100 && st->http_status < 200) return total;
        st->headers_done = true;
        // Validate instance identity FIRST (even on non-200), then HTTP 200 and exact text/event-stream MIME
        // BEFORE accepting any body frames (NEW-P1-02, P0-02, P1-05)!
        if (!st->expected_instance_id.empty()) {
            if (!st->header_instance_id.empty() && st->header_instance_id != st->expected_instance_id) {
                st->instance_mismatch = true;
                if (st->on_instance_mismatch) st->on_instance_mismatch(st->header_instance_id);
                return 0;  // immediately abort libcurl transfer
            }
            if (st->instance_header_count != 1 || st->header_instance_id != st->expected_instance_id) {
                st->headers_valid = false;
                return 0;  // missing/duplicate X-Shioaji-Instance rejected fail-closed
            }
        }
        if (st->http_status != 200 || st->content_type_mime != "text/event-stream") {
            st->headers_valid = false;
            return 0;  // abort BEFORE write_cb sees any non-200 or wrong-MIME body!
        }
        st->headers_valid = true;
    }
    return total;
}

void consume_sse_line(SseStreamState& st, std::string_view line) {
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) {
        if (st.frame_overflow) {
            if (st.on_overflow) st.on_overflow();
        } else if ((!st.data_buf.empty() || st.event_name == "halt_stk_us") && st.on_frame) {
            // R8-08: empty data on named halt_stk_us MUST still reach process_frame so halt coverage degrades!
            st.on_frame(st.event_name.empty() ? std::string_view("message") : std::string_view(st.event_name),
                        st.data_buf);
        }
        st.event_name.clear();
        st.data_buf.clear();
        st.frame_overflow = false;
        return;
    }
    if (line.front() == ':') return;  // comments do NOT forge event liveness
    if (st.frame_overflow) return;
    const std::size_t colon = line.find(':');
    const std::string_view field_name = colon == std::string_view::npos ? line : line.substr(0, colon);
    std::string_view value = colon == std::string_view::npos ? std::string_view() : line.substr(colon + 1);
    if (!value.empty() && value.front() == ' ') value.remove_prefix(1);
    if (field_name == "event") {
        if (value.size() <= 128) st.event_name.assign(value);
    } else if (field_name == "data") {
        if (st.data_buf.size() + value.size() + 1 > NativeSseClient::kMaxFrameBytes) {
            st.frame_overflow = true;
            st.data_buf.clear();
            return;
        }
        if (!st.data_buf.empty()) st.data_buf.push_back('\n');
        st.data_buf.append(value.data(), value.size());
    }
}

std::size_t sse_write_cb(char* ptr, std::size_t size, std::size_t nmemb, void* user) {
    const std::size_t total = size * nmemb;
    auto* st = static_cast<SseStreamState*>(user);
    if (!st->headers_done || !st->headers_valid || st->instance_mismatch) return 0;
    const std::string_view chunk(ptr, total);
    std::size_t pos = 0;
    while (pos < chunk.size()) {
        const std::size_t nl = chunk.find('\n', pos);
        if (nl == std::string_view::npos) {
            if (st->line_buf.size() + (chunk.size() - pos) > NativeSseClient::kMaxFrameBytes) {
                st->frame_overflow = true;
                st->line_buf.clear();
            } else {
                st->line_buf.append(chunk.data() + pos, chunk.size() - pos);
            }
            break;
        }
        if (st->line_buf.empty()) {
            consume_sse_line(*st, chunk.substr(pos, nl - pos));
        } else {
            if (st->line_buf.size() + (nl - pos) > NativeSseClient::kMaxFrameBytes) {
                st->frame_overflow = true;
                st->line_buf.clear();
            } else {
                st->line_buf.append(chunk.data() + pos, nl - pos);
                consume_sse_line(*st, st->line_buf);
                st->line_buf.clear();
            }
        }
        pos = nl + 1;
    }
    return total;
}

}  // namespace

std::string format_tw_datetime_iso(std::string_view date, std::string_view time_str) {
    const std::string_view d = core::text::py_strip(date);
    const std::string_view t = core::text::py_strip(time_str);
    if (d.empty() || t.empty()) return {};
    std::string combined;
    combined.reserve(d.size() + 1 + t.size() + 6);
    combined.append(d);
    for (char& ch : combined) {
        if (ch == '/') ch = '-';
    }
    combined.push_back('T');
    combined.append(t);
    return format_tw_iso_from_str(combined);
}

// Strict UTC epoch microseconds range: 2001-09-09 .. 2100-01-01 (rejects sec/ms/ns wrong-unit values!).
std::string format_us_micros_iso_utc(std::int64_t epoch_us) {
    constexpr std::int64_t kMinUs = 1'000'000'000'000'000LL;
    constexpr std::int64_t kMaxUs = 4'102'444'800'000'000LL;
    if (epoch_us < kMinUs || epoch_us > kMaxUs) return {};
    return core::format_iso_utc(epoch_us / 1'000LL);
}

std::optional<NormalizedSseEvent> normalize_sse_event(const std::string& session_id, std::string_view event_name,
                                                      const FeedJson& payload, std::int64_t recv_ns,
                                                      NativeReportIdentity& report_id, std::int64_t now_mono_ms) {
    // NEW-P1-02: require valid JSON object BEFORE recognizing heartbeat or any financial event!
    if (!payload.is_object()) return std::nullopt;
    const std::string payload_type = wire_str(field(payload, "type"));
    // R8-08: named halt_stk_us MUST NEVER be short-circuited into a valid heartbeat when payload contains type:"heartbeat"!
    if (event_name != "halt_stk_us" && (event_name == "heartbeat" || payload_type == "heartbeat")) {
        if (event_name == "heartbeat" && !payload_type.empty() && payload_type != "heartbeat") return std::nullopt;
        // P2: require positive heartbeat identity (type=="heartbeat", non-empty connection_id, or integer ts) — reject empty {}!
        const bool has_hb_sig = payload_type == "heartbeat" || !wire_str(field(payload, "connection_id")).empty() ||
                                strict_json_int64(field(payload, "ts")).has_value() ||
                                !wire_str(field(payload, "timestamp")).empty();
        if (!has_hb_sig) return std::nullopt;
        NormalizedSseEvent hb;
        hb.is_heartbeat = true;
        return hb;
    }

    if (event_name == "tick_stk" || event_name == "bidask_stk") {
        const bool is_tick = (event_name == "tick_stk");
        FeedJson body = payload;
        const std::string code = wire_str(field(body, "code"));
        if (code.empty()) return std::nullopt;
        if (field(body, "datetime").is_null() || wire_str(field(body, "datetime")).empty()) {
            const std::string iso = format_tw_datetime_iso(wire_str(field(body, "date")), wire_str(field(body, "time")));
            if (!iso.empty()) body["datetime"] = iso;
        } else {
            const std::string iso = format_tw_iso_from_str(wire_str(field(body, "datetime")));
            if (!iso.empty()) body["datetime"] = iso;
            else body["datetime"] = nullptr;
        }
        NormalizedSseEvent out;
        out.method = is_tick ? "evt.tick" : "evt.bidask";
        FeedJson p = FeedJson::object();
        p["session_id"] = session_id;
        p["region"] = "TW";
        p["code"] = code;
        p["intraday_odd"] = field(body, "intraday_odd").is_boolean() ? field(body, "intraday_odd").get<bool>() : false;
        if (field(body, "simtrade").is_boolean()) p["simtrade"] = field(body, "simtrade").get<bool>();
        else p["simtrade"] = nullptr;
        p[is_tick ? "tick" : "bidask"] = std::move(body);
        p["recv_ns"] = recv_ns;
        out.params = std::move(p);
        return out;
    }

    if (event_name == "tick_stk_us" || event_name == "bidask_stk_us") {
        const bool is_tick = (event_name == "tick_stk_us");
        FeedJson body = payload;
        const std::string code = wire_str(field(body, "code"));
        if (code.empty()) return std::nullopt;
        normalize_us_micros_field(body, "datetime", "datetime_us");
        normalize_us_micros_field(body, "exchange_datetime", "exchange_datetime_us");
        NormalizedSseEvent out;
        out.method = is_tick ? "evt.tick" : "evt.bidask";
        FeedJson p = FeedJson::object();
        p["session_id"] = session_id;
        p["region"] = "US";
        p["code"] = code;
        p["intraday_odd"] = false;
        p["simtrade"] = false;
        p[is_tick ? "tick" : "bidask"] = std::move(body);
        p["recv_ns"] = recv_ns;
        out.params = std::move(p);
        return out;
    }

    if (event_name == "halt_stk_us") {
        const auto tstat = strict_json_int64(field(payload, "tradable_status"));
        const auto istat = strict_json_int64(field(payload, "instr_status"));
        const auto seq = strict_json_int64(field(payload, "seq"));
        const std::string scope = wire_str(field(payload, "scope"));
        const std::string scope_low = core::text::ascii_lower(core::text::py_strip(scope));
        const std::string exchange = wire_str(field(payload, "exchange"));
        const std::string code = wire_str(field(payload, "code"));
        // H10 + P0-10 + R7-14: validate scope/target/status domain/seq; empty {} or out-of-range tradable_status
        // (e.g. -1) MUST produce a malformed halt event so coverage degrades instead of being silently dropped!
        const bool bad_tstat = !field(payload, "tradable_status").is_null() && (!tstat || *tstat < 0 || *tstat > 3);
        const bool bad_istat = !field(payload, "instr_status").is_null() && (!istat || *istat < 0);
        const bool bad_seq = !field(payload, "seq").is_null() && (!seq || *seq < 0);
        const bool valid_scope = (scope_low == "market") || (scope_low == "exchange" && !exchange.empty()) ||
                                 (scope_low == "symbol" && !code.empty());
        const bool malformed = !valid_scope || bad_tstat || bad_istat || bad_seq || (!tstat && !istat);
        const bool is_halted =
            malformed || (tstat && (*tstat == 2 || *tstat == 3)) || (istat && (*istat == 20 || *istat == 27));
        NormalizedSseEvent out;
        out.method = "evt.halt";
        out.is_halt = true;
        out.halt_malformed = malformed;
        if (seq && *seq >= 0) out.halt_seq = seq;
        FeedJson p = FeedJson::object();
        p["session_id"] = session_id;
        p["region"] = "US";
        p["scope"] = scope;
        p["exchange"] = exchange;
        p["code"] = code;
        p["is_halted"] = is_halted;
        if (tstat) p["tradable_status"] = *tstat;
        if (const auto hr = strict_json_int64(field(payload, "halt_reason"))) p["halt_reason"] = *hr;
        if (istat) p["instr_status"] = *istat;
        if (!field(payload, "market_phase").is_null()) p["market_phase"] = field(payload, "market_phase");
        if (!field(payload, "session").is_null()) p["session"] = field(payload, "session");
        if (out.halt_seq) p["seq"] = *out.halt_seq;
        p["recv_ns"] = recv_ns;
        out.params = std::move(p);
        return out;
    }

    if (event_name == "order_event") {
        const std::string variant = wire_str(field(payload, "state"));
        const FeedJson& data_obj = field(payload, "data");
        if (!data_obj.is_object() || variant.empty() || !field(data_obj, variant.c_str()).is_object()) {
            return std::nullopt;
        }
        const FeedJson& inner = field(data_obj, variant.c_str());
        std::string grid_state;
        std::string grid_method;
        if (variant == "StockOrder") {
            grid_state = "SORDER";
            grid_method = "evt.order";
        } else if (variant == "StockDeal") {
            grid_state = "SDEAL";
            grid_method = "evt.trades";
        } else if (variant == "IntlOrder") {
            grid_state = "IORDER";
            grid_method = "evt.order";
        } else if (variant == "IntlDeal") {
            grid_state = "IDEAL";
            grid_method = "evt.trades";
        } else {
            return std::nullopt;
        }
        const std::string eid = wire_str(field(inner, "event_id"));
        const ReportIdOutcome oc = report_id.observe(eid, now_mono_ms);
        NormalizedSseEvent out;
        out.method = std::move(grid_method);
        if (oc == ReportIdOutcome::Duplicate) {
            out.dropped_duplicate = true;
            return out;
        }
        out.untrackable = (oc == ReportIdOutcome::Untrackable || oc == ReportIdOutcome::ExactOnly);
        out.gap_opened = (oc == ReportIdOutcome::GapOpened);
        FeedJson p = FeedJson::object();
        p["session_id"] = session_id;
        p["state"] = std::move(grid_state);
        p["state_name"] = variant;
        p["event"] = inner;
        p["recv_ns"] = recv_ns;
        out.params = std::move(p);
        return out;
    }
    return std::nullopt;
}

NativeSseClient::NativeSseClient(const core::IClock& clock, int stale_ms) : clock_(clock), stale_ms_(stale_ms) {}

NativeSseClient::~NativeSseClient() { stop(); }

void NativeSseClient::start(int daemon_gen, NativeEndpoint endpoint, std::string session_id,
                            std::string expected_instance_id, NativeSseCallbacks callbacks) {
    const std::lock_guard<std::mutex> lc(lifecycle_mu_);
    std::shared_ptr<RunToken> prev;
    {
        const std::lock_guard<std::mutex> tl(token_mu_);
        prev = std::move(current_token_);
    }
    if (prev) {
        prev->stop.store(true, std::memory_order_release);
        const std::lock_guard<std::mutex> wl(prev->wake_mu);
        if (prev->multi_handle != nullptr) (void)curl_multi_wakeup(static_cast<CURLM*>(prev->multi_handle));
    }
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        thread_.join();
    }

    auto tok = std::make_shared<RunToken>();
    tok->daemon_gen = daemon_gen;
    tok->sse_gen = ++next_sse_gen_;
    tok->endpoint = std::move(endpoint);
    tok->session_id = std::move(session_id);
    tok->expected_instance_id = std::move(expected_instance_id);
    tok->cbs = std::move(callbacks);
    {
        const std::lock_guard<std::mutex> lock(id_mu_);
        active_sse_gen_ = tok->sse_gen;
        report_id_.reset();
    }
    {
        const std::lock_guard<std::mutex> tl(token_mu_);
        current_token_ = tok;
    }
    live_.store(false, std::memory_order_release);
    last_activity_mono_.store(clock_.now_mono_ms(), std::memory_order_release);
    thread_ = std::thread([this, tok = std::move(tok)]() mutable { run_loop(std::move(tok)); });
}

void NativeSseClient::request_stop_for_gen(int daemon_gen) {
    std::shared_ptr<RunToken> tok;
    {
        const std::lock_guard<std::mutex> tl(token_mu_);
        tok = current_token_;
    }
    if (!tok) return;
    if (daemon_gen != 0 && tok->daemon_gen != daemon_gen) return;  // NEW-P0-02: never stop replacement SSE!
    tok->stop.store(true, std::memory_order_release);
    const std::lock_guard<std::mutex> wl(tok->wake_mu);
    if (tok->multi_handle != nullptr) {
        (void)curl_multi_wakeup(static_cast<CURLM*>(tok->multi_handle));
    }
}

void NativeSseClient::stop() {
    const std::lock_guard<std::mutex> lc(lifecycle_mu_);
    std::shared_ptr<RunToken> tok;
    {
        const std::lock_guard<std::mutex> tl(token_mu_);
        tok = std::move(current_token_);
    }
    if (tok) {
        tok->stop.store(true, std::memory_order_release);
        const std::lock_guard<std::mutex> wl(tok->wake_mu);
        if (tok->multi_handle != nullptr) {
            (void)curl_multi_wakeup(static_cast<CURLM*>(tok->multi_handle));
        }
    }
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        thread_.join();
    }
    live_.store(false, std::memory_order_release);
}

std::vector<std::string> NativeSseClient::poll_expired_gaps(std::int64_t now_mono_ms) {
    const std::lock_guard<std::mutex> lock(id_mu_);
    return report_id_.poll_expired_gaps(now_mono_ms);
}

ReportWatermark NativeSseClient::report_gap_watermark() const {
    const std::lock_guard<std::mutex> lock(id_mu_);
    return ReportWatermark{active_sse_gen_, report_id_.gap_watermark()};
}

bool NativeSseClient::report_continuity_degraded() const {
    const std::lock_guard<std::mutex> lock(id_mu_);
    return report_id_.continuity_degraded();
}

void NativeSseClient::mark_continuity_degraded() {
    const std::lock_guard<std::mutex> lock(id_mu_);
    report_id_.mark_degraded();
}

void NativeSseClient::acknowledge_report_recovery(ReportWatermark acked_watermark) {
    const std::lock_guard<std::mutex> lock(id_mu_);
    if (acked_watermark.sse_gen == 0 || acked_watermark.sse_gen != active_sse_gen_) return;
    report_id_.acknowledge_recovery(acked_watermark.watermark);
}

void NativeSseClient::sleep_interruptible(const RunToken& tok, int ms) {
    int left = ms;
    while (left > 0 && !tok.stop.load(std::memory_order_acquire)) {
        const int step = std::min(left, 100);
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
        left -= step;
    }
}

bool NativeSseClient::process_frame(const RunToken& tok, std::string_view event_name, std::string_view data_str) {
    const auto deliver_malformed_halt = [&]() {
        NormalizedSseEvent bad;
        bad.method = "evt.halt";
        bad.is_halt = true;
        bad.halt_malformed = true;
        bad.params = FeedJson{{"session_id", tok.session_id}, {"region", "US"}, {"scope", ""}, {"is_halted", true}};
        if (tok.cbs.on_event) {
            try {
                tok.cbs.on_event(bad);
            } catch (...) {
            }
        }
    };
    const auto parsed = parse_native_json(data_str);
    if (!parsed || !parsed->is_object()) {
        // R7-14: truncated JSON or non-object payload on halt_stk_us MUST degrade halt coverage, never drop silently!
        if (event_name == "halt_stk_us") deliver_malformed_halt();
        return false;
    }
    const std::int64_t now_mono = clock_.now_mono_ms();
    const std::int64_t recv_ns = clock_.now_utc_ms() * 1'000'000LL;
    std::optional<NormalizedSseEvent> ev;
    {
        const std::lock_guard<std::mutex> lock(id_mu_);
        ev = normalize_sse_event(tok.session_id, event_name, *parsed, recv_ns, report_id_, now_mono);
    }
    if (!ev) {
        if (event_name == "halt_stk_us") deliver_malformed_halt();
        return false;
    }
    // H10: malformed halt frames still deliver fail-closed coverage loss without advancing valid_frame_count_!
    if (!ev->halt_malformed) {
        last_activity_mono_.store(now_mono, std::memory_order_release);
        valid_frame_count_.fetch_add(1, std::memory_order_release);
    }
    if (ev->is_heartbeat || ev->dropped_duplicate) return true;
    if (tok.cbs.on_event) {
        try {
            tok.cbs.on_event(*ev);
        } catch (...) {
        }
    }
    return !ev->halt_malformed;
}

void NativeSseClient::run_loop(std::shared_ptr<RunToken> tok) {
    bool ever_connected = false;
    int normal_backoff_ms = 500;
    int stale_backoff_ms = 2'000;

    while (!tok->stop.load(std::memory_order_acquire)) {
        if (tok->endpoint.use_uds) {
            if (verify_uds_permissions(tok->endpoint.uds_path).has_value()) {
                sleep_interruptible(*tok, normal_backoff_ms);
                normal_backoff_ms = std::min(normal_backoff_ms * 2, 15'000);
                continue;
            }
        } else if (!is_loopback_http_url(tok->endpoint.base_url)) {
            return;
        }

        std::unique_ptr<CURLM, MultiCloser> multi(curl_multi_init());
        std::unique_ptr<CURL, EasyCloser> easy(curl_easy_init());
        if (!multi || !easy) {
            sleep_interruptible(*tok, 1'000);
            continue;
        }
        {
            const std::lock_guard<std::mutex> lock(tok->wake_mu);
            tok->multi_handle = multi.get();
        }

        const std::string url =
            (tok->endpoint.use_uds ? std::string("http://localhost") : tok->endpoint.base_url) + "/api/v1/stream/data";
        curl_slist* raw_hdrs = nullptr;
        bool hdrs_ok = append_slist_checked(raw_hdrs, "Accept: text/event-stream") &&
                       append_slist_checked(raw_hdrs, "Cache-Control: no-cache");
        std::string auth_line;
        const core::crypto::WipeOnExit<std::string> wipe_auth(auth_line);
        if (hdrs_ok && !tok->endpoint.auth_header.empty()) {
            auth_line = "Authorization: " + tok->endpoint.auth_header;
            hdrs_ok = append_slist_checked(raw_hdrs, auth_line.c_str());
        }
        const std::unique_ptr<curl_slist, SlistCloser> hdrs(raw_hdrs);
        if (!hdrs_ok) {
            const std::lock_guard<std::mutex> lock(tok->wake_mu);
            tok->multi_handle = nullptr;
            sleep_interruptible(*tok, 1'000);
            continue;
        }

        SseStreamState st;
        st.expected_instance_id = tok->expected_instance_id;
        bool announced_live = false;
        bool received_valid_frame = false;
        last_activity_mono_.store(clock_.now_mono_ms(), std::memory_order_release);

        st.on_frame = [this, &tok, &received_valid_frame](std::string_view ev, std::string_view data) {
            if (process_frame(*tok, ev, data)) received_valid_frame = true;
        };
        st.on_overflow = [this, &tok]() {
            mark_continuity_degraded();
            if (tok->cbs.on_frame_overflow) {
                try {
                    tok->cbs.on_frame_overflow();
                } catch (...) {
                }
            }
        };
        st.on_instance_mismatch = [&tok](std::string_view inst) {
            // P0-02 + NEW-P0-02: stop ONLY this worker's RunToken and enqueue non-blocking teardown!
            tok->stop.store(true, std::memory_order_release);
            if (tok->cbs.on_instance_changed) {
                try {
                    tok->cbs.on_instance_changed(std::string(inst));
                } catch (...) {
                }
            }
        };

        CURL* h = easy.get();
        bool opt_ok = true;
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_URL, url.c_str());
        if (tok->endpoint.use_uds) opt_ok = opt_ok && setopt_ok(h, CURLOPT_UNIX_SOCKET_PATH, tok->endpoint.uds_path.c_str());
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_PROTOCOLS_STR, "http");
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_FOLLOWLOCATION, 0L);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_PROXY, "");
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_NOPROXY, "*");
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_NOSIGNAL, 1L);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_CONNECTTIMEOUT_MS, 5'000L);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_HTTPHEADER, hdrs.get());
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_HEADERFUNCTION, &sse_header_cb);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_HEADERDATA, &st);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_WRITEFUNCTION, &sse_write_cb);
        opt_ok = opt_ok && setopt_ok(h, CURLOPT_WRITEDATA, &st);
        if (!opt_ok) {
            const std::lock_guard<std::mutex> lock(tok->wake_mu);
            tok->multi_handle = nullptr;
            return;
        }

        curl_multi_add_handle(multi.get(), h);
        bool stale_hit = false;
        std::string disc_reason = "stream closed";

        int still_running = 1;
        while (still_running > 0 && !tok->stop.load(std::memory_order_acquire) && !st.instance_mismatch) {
            (void)curl_multi_perform(multi.get(), &still_running);
            if (!announced_live && st.headers_done && st.headers_valid && !st.instance_mismatch) {
                long code = 0;
                if (curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 200) {
                    announced_live = true;
                    live_.store(true, std::memory_order_release);
                    const bool is_reconnect = ever_connected;
                    ever_connected = true;
                    if (tok->cbs.on_connected) {
                        try {
                            tok->cbs.on_connected(is_reconnect);
                        } catch (...) {
                        }
                    }
                }
            }
            if (received_valid_frame) {
                normal_backoff_ms = 500;
                stale_backoff_ms = 2'000;
            }
            if (still_running == 0 || st.instance_mismatch) break;
            const std::int64_t idle_ms = clock_.now_mono_ms() - last_activity_mono_.load(std::memory_order_acquire);
            if (stale_ms_ > 0 && idle_ms >= stale_ms_) {
                stale_hit = true;
                disc_reason = "SSE heartbeat stale (" + std::to_string(idle_ms) + "ms)";
                break;
            }
            int numfds = 0;
            (void)curl_multi_poll(multi.get(), nullptr, 0, 150, &numfds);
        }

        if (still_running == 0) {
            int msgs = 0;
            while (CURLMsg* m = curl_multi_info_read(multi.get(), &msgs)) {
                if (m->msg == CURLMSG_DONE && m->data.result != CURLE_OK) {
                    disc_reason = std::string(curl_easy_strerror(m->data.result));
                }
            }
        }

        curl_multi_remove_handle(multi.get(), h);
        {
            const std::lock_guard<std::mutex> lock(tok->wake_mu);
            tok->multi_handle = nullptr;
        }
        const bool was_live = live_.exchange(false, std::memory_order_acq_rel);
        if (st.instance_mismatch) {
            if (was_live && tok->cbs.on_disconnected) {
                try {
                    tok->cbs.on_disconnected("X-Shioaji-Instance mismatch", false);
                } catch (...) {
                }
            }
            return;
        }
        if (!tok->stop.load(std::memory_order_acquire)) {
            if (was_live && tok->cbs.on_disconnected) {
                try {
                    tok->cbs.on_disconnected(disc_reason, stale_hit);
                } catch (...) {
                }
            }
            if (stale_hit) {
                sleep_interruptible(*tok, stale_backoff_ms);
                stale_backoff_ms = std::min(stale_backoff_ms * 2, 300'000);
            } else {
                sleep_interruptible(*tok, normal_backoff_ms);
                normal_backoff_ms = std::min(normal_backoff_ms * 2, 15'000);
            }
        }
    }
}

}  // namespace gt::broker::native
