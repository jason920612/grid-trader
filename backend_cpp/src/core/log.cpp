// GridTrader route C - structured logging (see log.hpp).
#include "core/log.hpp"

#include "core/text.hpp"

#include <iostream>

namespace gt::core {
namespace {

void append_json_string(std::string& out, std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    // M4 P1-5: every line must stay valid JSON - a string that is not valid UTF-8 (a raw SDK / OS message) gets its
    // non-ASCII bytes escaped as \u00XX instead of being copied verbatim.
    const bool utf8_ok = text::valid_utf8(s);
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (!utf8_ok && u >= 0x80U) {
            out += "\\u00";
            out.push_back(kHex[u >> 4]);
            out.push_back(kHex[u & 0x0FU]);
        } else if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (u < 0x20U) {
            out += "\\u00";
            out.push_back(kHex[u >> 4]);
            out.push_back(kHex[u & 0x0FU]);
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
}

}  // namespace

std::string_view to_string(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Debug: return "debug";
        case LogLevel::Info: return "info";
        case LogLevel::Warn: return "warn";
        case LogLevel::Error: return "error";
    }
    return "";
}

bool is_secret_key(std::string_view key) noexcept {
    const std::string k = text::ascii_lower(key);
    for (const std::string_view needle : {"api_key", "apikey", "secret", "token", "password", "passwd", "pin",
                                          "ca_path", "ca_passwd", "person_id", "master_key", "signing_key",
                                          "authorization", "cookie", "private_key", "broker_account_id"}) {
        if (text::contains(k, needle)) return true;
    }
    return false;
}

std::string format_log_line(std::int64_t ts_ms, LogLevel level, std::string_view event,
                            const std::vector<LogField>& fields) {
    std::string out = "{\"ts_ms\":" + std::to_string(ts_ms) + ",\"level\":\"" + std::string(to_string(level)) +
                      "\",\"event\":";
    append_json_string(out, event);
    for (const auto& f : fields) {
        out.push_back(',');
        append_json_string(out, f.key);
        out.push_back(':');
        if (is_secret_key(f.key) || std::holds_alternative<Redacted>(f.value)) {
            out += "\"***\"";
        } else if (const auto* i = std::get_if<std::int64_t>(&f.value)) {
            out += std::to_string(*i);
        } else if (const auto* b = std::get_if<bool>(&f.value)) {
            out += *b ? "true" : "false";
        } else if (const auto* s = std::get_if<std::string>(&f.value)) {
            append_json_string(out, *s);
        }
    }
    out.push_back('}');
    return out;
}

void StreamLogSink::write(std::string_view line) {
    const std::lock_guard<std::mutex> lock(mutex_);
    out_.write(line.data(), static_cast<std::streamsize>(line.size()));
    out_.put('\n');
    out_.flush();
}

std::shared_ptr<const Logger> make_stderr_json_logger(LogLevel min_level) {
    return std::make_shared<const Logger>(std::make_shared<StreamLogSink>(std::cerr), min_level);
}

}  // namespace gt::core
