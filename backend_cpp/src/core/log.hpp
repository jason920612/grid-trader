// GridTrader route C - tiny structured logging interface (one NDJSON object per line) that cannot leak secrets:
//   * values wrapped in Secret<> always render as "***";
//   * any field whose key looks secret (api_key, secret, token, password, passwd, pin, ca_path, person_id,
//     master_key, signing_key, authorization, cookie) is redacted regardless of its value type.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace gt::core {

enum class LogLevel : std::uint8_t { Debug, Info, Warn, Error };
std::string_view to_string(LogLevel level) noexcept;

// Holds a secret; there is deliberately no accessor that formats it.
template <class T>
class Secret {
public:
    explicit Secret(T value) : value_(std::move(value)) {}
    [[nodiscard]] const T& reveal() const noexcept { return value_; }

private:
    T value_;
};
struct Redacted {};

struct LogField {
    using Value = std::variant<std::int64_t, bool, std::string, Redacted>;
    std::string key;
    Value value;
    LogField(std::string k, std::int64_t v) : key(std::move(k)), value(v) {}
    LogField(std::string k, int v) : key(std::move(k)), value(static_cast<std::int64_t>(v)) {}
    LogField(std::string k, bool v) : key(std::move(k)), value(v) {}
    LogField(std::string k, std::string v) : key(std::move(k)), value(std::move(v)) {}
    LogField(std::string k, std::string_view v) : key(std::move(k)), value(std::string(v)) {}
    LogField(std::string k, const char* v) : key(std::move(k)), value(std::string(v)) {}
    template <class T>
    LogField(std::string k, const Secret<T>&) : key(std::move(k)), value(Redacted{}) {}
};

bool is_secret_key(std::string_view key) noexcept;
// {"ts_ms":..,"level":"info","event":"...","k":v,...} with JSON string escaping and secret redaction.
std::string format_log_line(std::int64_t ts_ms, LogLevel level, std::string_view event,
                            const std::vector<LogField>& fields);

class ILogSink {
public:
    virtual ~ILogSink() = default;
    virtual void write(std::string_view line) = 0;

protected:
    ILogSink() = default;
    ILogSink(const ILogSink&) = default;
    ILogSink& operator=(const ILogSink&) = default;
};

// Collects lines in memory (tests).
class MemoryLogSink final : public ILogSink {
public:
    void write(std::string_view line) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        lines_.emplace_back(line);
    }
    [[nodiscard]] std::vector<std::string> lines() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return lines_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> lines_;
};

// M4 P1-5: the production sink - one JSON object per line on a stream (stderr in gridtrader_cpp).  Thread-safe: a
// whole line (+ a newline) is written and flushed under one mutex, so concurrent engine / HTTP / notifier threads never
// interleave inside a line.  A line containing a raw newline (impossible from format_log_line) is never split.
class StreamLogSink final : public ILogSink {
public:
    explicit StreamLogSink(std::ostream& out) : out_(out) {}
    void write(std::string_view line) override;

private:
    std::mutex mutex_;
    std::ostream& out_;
};

class Logger {
public:
    Logger(std::shared_ptr<ILogSink> sink, LogLevel min_level) : sink_(std::move(sink)), min_level_(min_level) {}
    void log(std::int64_t ts_ms, LogLevel level, std::string_view event, const std::vector<LogField>& fields = {}) const {
        if (sink_ == nullptr || static_cast<int>(level) < static_cast<int>(min_level_)) return;
        sink_->write(format_log_line(ts_ms, level, event, fields));
    }

private:
    std::shared_ptr<ILogSink> sink_;
    LogLevel min_level_;
};

// A Logger writing JSON lines to std::cerr (unbuffered stderr; the stdout ready line stays machine-readable).
std::shared_ptr<const Logger> make_stderr_json_logger(LogLevel min_level);

}  // namespace gt::core
