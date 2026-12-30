#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace httpserver {

enum class LogLevel : std::uint8_t {
    kDebug = 0,
    kInfo = 1,
    kWarn = 2,
    kError = 3,
    kOff = 4,
};

std::string_view logLevelToString(LogLevel level) noexcept;
std::optional<LogLevel> parseLogLevel(std::string_view text) noexcept;

// Escapes '\r' and '\n' and replaces other ASCII control characters (including '\0')
// with spaces to prevent multi-line log injection from untrusted fields.
std::string sanitizeLogField(std::string_view input);

enum class LogMode : std::uint8_t {
    kAsync,
    kSyncStderr,
};

struct AsyncLoggerConfig {
    LogMode mode = LogMode::kAsync;
    LogLevel minLevel = LogLevel::kInfo;
    // Empty writes to stderr; non-empty appends to a single file path (no rotation).
    std::string filePath;
    std::size_t bufferSize = 1024 * 1024;
    std::size_t maxPendingBuffers = 16;
    std::chrono::milliseconds flushInterval{1000};
    std::size_t maxLineBytes = 4096;
    std::chrono::milliseconds errorAlertInterval{5000};
    bool useLocalTime = false;
};

// Explicit RAII double-buffered async logger (no global singleton).
// In shutdown order, stop() must be called only after Worker Pool, Sub Loops,
// and Main Loop have all joined.
class AsyncLogger {
public:
    explicit AsyncLogger(AsyncLoggerConfig config = {});
    ~AsyncLogger();

    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;
    AsyncLogger(AsyncLogger&&) = delete;
    AsyncLogger& operator=(AsyncLogger&&) = delete;

    [[nodiscard]] bool start(std::string* errorOut = nullptr);

    // Thread-safe, idempotent stop: flushes remaining buffers and joins flush thread.
    // Any log() call after stop() returns immediately.
    void stop() noexcept;

    bool shouldLog(LogLevel level) const noexcept {
        return static_cast<std::uint8_t>(level) < static_cast<std::uint8_t>(LogLevel::kOff) &&
               static_cast<std::uint8_t>(level) >=
                   static_cast<std::uint8_t>(minLevel_.load(std::memory_order_relaxed));
    }

    void setLevel(LogLevel level) noexcept {
        minLevel_.store(level, std::memory_order_relaxed);
    }

    LogLevel level() const noexcept {
        return minLevel_.load(std::memory_order_relaxed);
    }

    void log(LogLevel level, std::string_view message) noexcept;

    void debug(std::string_view message) noexcept { log(LogLevel::kDebug, message); }
    void info(std::string_view message) noexcept { log(LogLevel::kInfo, message); }
    void warn(std::string_view message) noexcept { log(LogLevel::kWarn, message); }
    void error(std::string_view message) noexcept { log(LogLevel::kError, message); }

    std::uint64_t totalDroppedLogs() const noexcept {
        return totalDroppedLogs_.load(std::memory_order_relaxed);
    }

private:
    struct FixedBuffer {
        std::unique_ptr<char[]> data;
        std::size_t capacity = 0;
        std::size_t used = 0;
        std::uint64_t lineCount = 0;

        explicit FixedBuffer(std::size_t cap)
            : data(new char[cap]),
              capacity(cap) {}

        std::size_t available() const noexcept { return capacity - used; }
        bool empty() const noexcept { return used == 0; }

        void append(const char* src, std::size_t len) noexcept;
        void reset() noexcept {
            used = 0;
            lineCount = 0;
        }
    };

    bool validateConfig(std::string* errorOut) const;
    void recordDropped(std::uint64_t count) noexcept;
    void flushThreadLoop();
    void emitThrottledErrorAlert(int err, std::uint64_t droppedCount) noexcept;

    AsyncLoggerConfig config_;
    std::atomic<LogLevel> minLevel_{LogLevel::kInfo};

    std::mutex lifecycleMutex_;
    std::thread flushThread_;
    int fd_ = -1;
    bool ownsFd_ = false;
    bool started_ = false;
    bool stopped_ = false;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::unique_ptr<FixedBuffer> currentBuffer_;
    std::unique_ptr<FixedBuffer> nextBuffer_;
    std::vector<std::unique_ptr<FixedBuffer>> pendingBuffers_;
    bool running_ = false;
    bool stopping_ = false;

    // Monotonic total dropped count (never reset) for MetricsSnapshot / Prometheus.
    alignas(64) std::atomic<std::uint64_t> totalDroppedLogs_{0};
    // Interval dropped count consumed atomically via exchange(0, acq_rel) by flush thread.
    alignas(64) std::atomic<std::uint64_t> pendingDropped_{0};

    // Accessed only by the single background flush thread.
    bool hasErrorAlertTime_ = false;
    std::chrono::steady_clock::time_point lastErrorAlertTime_{};
};

} // namespace httpserver
