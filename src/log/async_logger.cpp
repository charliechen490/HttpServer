#include "httpserver/log/async_logger.h"

#include "http/ascii_utils.h"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/syscall.h>
#include <type_traits>
#include <unistd.h>

namespace httpserver {
namespace {

inline constexpr std::size_t kMinBufferSize = 256;
inline constexpr std::size_t kMinLineBytes = 64;
inline constexpr std::size_t kMaxAllowedLineBytes = 8192;
inline constexpr std::size_t kMaxRecycleBuffers = 2;

std::string_view formatErrText(int err, char* buf, std::size_t len) noexcept {
    if (len == 0) {
        return {};
    }
    buf[0] = '\0';
    const auto res = ::strerror_r(err, buf, len);
    if constexpr (std::is_same_v<decltype(res), char* const>) {
        return res != nullptr ? std::string_view(res) : std::string_view("unknown error");
    } else if constexpr (std::is_same_v<decltype(res), const char* const>) {
        return res != nullptr ? std::string_view(res) : std::string_view("unknown error");
    } else {
        return res == 0 ? std::string_view(buf) : std::string_view("unknown error");
    }
}

bool writeAll(int fd, const char* data, std::size_t len, int& errOut) noexcept {
    std::size_t written = 0;
    while (written < len) {
        const ssize_t n = ::write(fd, data + written, len - written);
        if (n > 0) {
            written += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        errOut = (n < 0) ? errno : EIO;
        return false;
    }
    return true;
}

// Combined thread_local cache for Linux thread ID (SYS_gettid) and POSIX
// second-granularity timestamp string (gmtime_r / localtime_r).
struct ThreadLogCache {
    pid_t tid = 0;
    char tidBuf[24]{};
    std::size_t tidLen = 0;

    std::time_t cachedSec = -1;
    bool cachedUseLocalTime = false;
    char timeBuf[24]{};
    std::size_t timeLen = 0;

    void ensureTid() noexcept {
        if (tid != 0) {
            return;
        }
        tid = static_cast<pid_t>(::syscall(SYS_gettid));
        const auto res = std::to_chars(tidBuf, tidBuf + sizeof(tidBuf), tid);
        tidLen = (res.ec == std::errc{})
                     ? static_cast<std::size_t>(res.ptr - tidBuf)
                     : 0;
    }

    void ensureSecondTimestamp(std::time_t sec, bool useLocalTime) noexcept {
        if (cachedSec == sec && cachedUseLocalTime == useLocalTime && timeLen > 0) {
            return;
        }
        struct tm tmBuf{};
        const struct tm* tmPtr =
            useLocalTime ? ::localtime_r(&sec, &tmBuf) : ::gmtime_r(&sec, &tmBuf);
        if (tmPtr == nullptr) {
            std::memcpy(timeBuf, "1970-01-01 00:00:00", 19);
            timeLen = 19;
        } else {
            const int written = std::snprintf(
                timeBuf,
                sizeof(timeBuf),
                "%04d-%02d-%02d %02d:%02d:%02d",
                tmBuf.tm_year + 1900,
                tmBuf.tm_mon + 1,
                tmBuf.tm_mday,
                tmBuf.tm_hour,
                tmBuf.tm_min,
                tmBuf.tm_sec);
            timeLen = written > 0 ? static_cast<std::size_t>(written) : 0;
        }
        cachedSec = sec;
        cachedUseLocalTime = useLocalTime;
    }
};

thread_local ThreadLogCache tLogCache;

// Returns false if more bytes remain than `limit`, setting `truncated = true`.
template <typename EmitFn>
void sanitizeControlChars(std::string_view input, EmitFn&& emit) {
    for (const char ch : input) {
        if (ch == '\r') {
            if (!emit('\\', 'r')) {
                return;
            }
        } else if (ch == '\n') {
            if (!emit('\\', 'n')) {
                return;
            }
        } else {
            const unsigned char u = static_cast<unsigned char>(ch);
            if (!emit((u < 0x20 || u == 0x7f) ? ' ' : ch)) {
                return;
            }
        }
    }
}

std::size_t formatLogLine(char* out,
                          std::size_t maxLineBytes,
                          LogLevel level,
                          std::string_view message,
                          bool useLocalTime) noexcept {
    const auto now = std::chrono::system_clock::now();
    const auto sinceEpochMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    std::time_t sec = static_cast<std::time_t>(sinceEpochMs / 1000);
    std::int64_t ms = sinceEpochMs % 1000;
    if (ms < 0) {
        ms += 1000;
        sec -= 1;
    }

    tLogCache.ensureTid();
    tLogCache.ensureSecondTimestamp(sec, useLocalTime);

    const std::string_view levelText = logLevelToString(level);

    // Format prefix: "[YYYY-MM-DD HH:MM:SS.mmm] [LEVEL] [tid] "
    const int prefixLen = std::snprintf(
        out,
        maxLineBytes,
        "[%.*s.%03d] [%.*s] [%.*s] ",
        static_cast<int>(tLogCache.timeLen),
        tLogCache.timeBuf,
        static_cast<int>(ms),
        static_cast<int>(levelText.size()),
        levelText.data(),
        static_cast<int>(tLogCache.tidLen),
        tLogCache.tidBuf);
    if (prefixLen <= 0) {
        return 0;
    }

    std::size_t pos = static_cast<std::size_t>(prefixLen);
    if (pos >= maxLineBytes - 1) {
        pos = maxLineBytes - 4;
        std::memcpy(out + pos, "...\n", 4);
        return maxLineBytes;
    }

    const std::size_t bodyLimit = maxLineBytes - 1; // Reserve final '\n'.
    bool truncated = false;

    sanitizeControlChars(message, [&](auto... chars) {
        constexpr std::size_t kCount = sizeof...(chars);
        if (pos + kCount > bodyLimit) {
            truncated = true;
            return false;
        }
        ((out[pos++] = chars), ...);
        return true;
    });

    if (truncated) {
        const std::size_t tailStart = maxLineBytes - 4;
        std::memcpy(out + tailStart, "...\n", 4);
        return maxLineBytes;
    }

    out[pos++] = '\n';
    return pos;
}

std::size_t formatDroppedSummaryLine(char* out,
                                     std::size_t maxLineBytes,
                                     std::uint64_t droppedCount,
                                     bool useLocalTime) noexcept {
    char msg[64]{};
    const int n = std::snprintf(
        msg, sizeof(msg), "[dropped %llu log lines]", static_cast<unsigned long long>(droppedCount));
    const std::string_view msgView =
        n > 0 ? std::string_view(msg, static_cast<std::size_t>(n)) : std::string_view{};
    return formatLogLine(out, maxLineBytes, LogLevel::kWarn, msgView, useLocalTime);
}

} // namespace

std::string_view logLevelToString(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::kDebug:
            return "DEBUG";
        case LogLevel::kInfo:
            return "INFO";
        case LogLevel::kWarn:
            return "WARN";
        case LogLevel::kError:
            return "ERROR";
        case LogLevel::kOff:
            return "OFF";
    }
    return "UNKNOWN";
}

std::optional<LogLevel> parseLogLevel(std::string_view text) noexcept {
    if (detail::equalsAsciiIgnoreCase(text, "debug")) {
        return LogLevel::kDebug;
    }
    if (detail::equalsAsciiIgnoreCase(text, "info")) {
        return LogLevel::kInfo;
    }
    if (detail::equalsAsciiIgnoreCase(text, "warn") ||
        detail::equalsAsciiIgnoreCase(text, "warning")) {
        return LogLevel::kWarn;
    }
    if (detail::equalsAsciiIgnoreCase(text, "error")) {
        return LogLevel::kError;
    }
    if (detail::equalsAsciiIgnoreCase(text, "off")) {
        return LogLevel::kOff;
    }
    return std::nullopt;
}

std::string sanitizeLogField(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    sanitizeControlChars(input, [&](auto... chars) {
        (out.push_back(chars), ...);
        return true;
    });
    return out;
}

void AsyncLogger::recordDropped(std::uint64_t count) noexcept {
    totalDroppedLogs_.fetch_add(count, std::memory_order_relaxed);
    pendingDropped_.fetch_add(count, std::memory_order_acq_rel);
}

void AsyncLogger::FixedBuffer::append(const char* src, std::size_t len) noexcept {
    std::memcpy(data.get() + used, src, len);
    used += len;
    ++lineCount;
}

AsyncLogger::AsyncLogger(AsyncLoggerConfig config)
    : config_(std::move(config)),
      minLevel_(config_.minLevel) {}

AsyncLogger::~AsyncLogger() {
    stop();
}

bool AsyncLogger::validateConfig(std::string* errorOut) const {
    if (config_.bufferSize < kMinBufferSize) {
        if (errorOut != nullptr) {
            *errorOut = "AsyncLogger bufferSize must be >= 256 bytes";
        }
        return false;
    }
    if (config_.maxPendingBuffers == 0) {
        if (errorOut != nullptr) {
            *errorOut = "AsyncLogger maxPendingBuffers must be >= 1";
        }
        return false;
    }
    if (config_.flushInterval.count() <= 0) {
        if (errorOut != nullptr) {
            *errorOut = "AsyncLogger flushInterval must be > 0";
        }
        return false;
    }
    if (config_.maxLineBytes < kMinLineBytes || config_.maxLineBytes > kMaxAllowedLineBytes ||
        config_.maxLineBytes >= config_.bufferSize) {
        if (errorOut != nullptr) {
            *errorOut = "AsyncLogger maxLineBytes must be in [64, 8192] and < bufferSize";
        }
        return false;
    }
    return true;
}

bool AsyncLogger::start(std::string* errorOut) {
    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
    if (started_ || stopped_) {
        if (errorOut != nullptr) {
            *errorOut = stopped_ ? "AsyncLogger cannot restart after stop"
                                 : "AsyncLogger already started";
        }
        return false;
    }
    if (!validateConfig(errorOut)) {
        return false;
    }

    if (config_.mode == LogMode::kSyncStderr) {
        std::lock_guard<std::mutex> lock(mutex_);
        started_ = true;
        running_ = true;
        return true;
    }

    int fd = STDERR_FILENO;
    bool ownsFd = false;
    if (!config_.filePath.empty()) {
        fd = ::open(config_.filePath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) {
            if (errorOut != nullptr) {
                char errBuf[128]{};
                *errorOut = "failed to open log file: ";
                *errorOut += formatErrText(errno, errBuf, sizeof(errBuf));
            }
            return false;
        }
        ownsFd = true;
    }

    try {
        auto buf1 = std::make_unique<FixedBuffer>(config_.bufferSize);
        auto buf2 = std::make_unique<FixedBuffer>(config_.bufferSize);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            fd_ = fd;
            ownsFd_ = ownsFd;
            currentBuffer_ = std::move(buf1);
            nextBuffer_ = std::move(buf2);
            pendingBuffers_.reserve(config_.maxPendingBuffers + 1);
            running_ = true;
            stopping_ = false;
        }

        flushThread_ = std::thread([this]() { flushThreadLoop(); });
        started_ = true;
        return true;
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            running_ = false;
            currentBuffer_.reset();
            nextBuffer_.reset();
            fd_ = -1;
            ownsFd_ = false;
        }
        if (ownsFd) {
            ::close(fd);
        }
        if (errorOut != nullptr) {
            *errorOut = "failed to start AsyncLogger flush thread";
        }
        return false;
    }
}

void AsyncLogger::stop() noexcept {
    // Hold lifecycleMutex_ across join() and close() so concurrent stop() callers
    // never return before the flush thread has fully exited and released fd_.
    // Neither flushThreadLoop() nor log() ever acquires lifecycleMutex_.
    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
    if (stopped_) {
        return;
    }
    stopped_ = true;

    std::thread threadToJoin;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        running_ = false;
    }
    cv_.notify_all();

    if (flushThread_.joinable()) {
        threadToJoin = std::move(flushThread_);
    }
    if (threadToJoin.joinable()) {
        threadToJoin.join();
    }

    int fdToClose = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ownsFd_ && fd_ >= 0) {
            fdToClose = fd_;
        }
        fd_ = -1;
        ownsFd_ = false;
        currentBuffer_.reset();
        nextBuffer_.reset();
        pendingBuffers_.clear();
    }

    if (fdToClose >= 0) {
        ::close(fdToClose);
    }
}

void AsyncLogger::log(LogLevel level, std::string_view message) noexcept {
    if (!shouldLog(level)) {
        return;
    }

    char line[kMaxAllowedLineBytes];
    const std::size_t maxLine = config_.maxLineBytes;
    const std::size_t lineLen = formatLogLine(line, maxLine, level, message, config_.useLocalTime);
    if (lineLen == 0) {
        return;
    }

    if (config_.mode == LogMode::kSyncStderr) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || stopping_) {
            return;
        }
        int err = 0;
        (void)writeAll(STDERR_FILENO, line, lineLen, err);
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ || stopping_) {
        return;
    }
    if (!currentBuffer_) {
        recordDropped(1);
        return;
    }

    if (currentBuffer_->available() >= lineLen) {
        currentBuffer_->append(line, lineLen);
        return;
    }

    if (pendingBuffers_.size() >= config_.maxPendingBuffers) {
        recordDropped(1);
        return;
    }

    // Allocate replacement BEFORE moving currentBuffer_ so an OOM failure
    // never leaves currentBuffer_ null or loses accounting across stop().
    std::unique_ptr<FixedBuffer> replacement;
    if (nextBuffer_) {
        replacement = std::move(nextBuffer_);
    } else {
        try {
            replacement = std::make_unique<FixedBuffer>(config_.bufferSize);
        } catch (...) {
            recordDropped(1);
            return;
        }
    }

    try {
        pendingBuffers_.push_back(std::move(currentBuffer_));
    } catch (...) {
        nextBuffer_ = std::move(replacement);
        recordDropped(1);
        return;
    }

    currentBuffer_ = std::move(replacement);
    currentBuffer_->append(line, lineLen);
    cv_.notify_one();
}

void AsyncLogger::emitThrottledErrorAlert(int err, std::uint64_t droppedCount) noexcept {
    const auto now = std::chrono::steady_clock::now();
    if (hasErrorAlertTime_ && now - lastErrorAlertTime_ < config_.errorAlertInterval) {
        return;
    }
    hasErrorAlertTime_ = true;
    lastErrorAlertTime_ = now;

    char errBuf[128]{};
    const std::string_view errText = formatErrText(err, errBuf, sizeof(errBuf));
    char alert[256]{};
    const int n = std::snprintf(
        alert,
        sizeof(alert),
        "[AsyncLogger] write error (%d: %.*s), dropped %llu log lines\n",
        err,
        static_cast<int>(errText.size()),
        errText.data(),
        static_cast<unsigned long long>(droppedCount));
    if (n > 0) {
        int ignored = 0;
        (void)writeAll(STDERR_FILENO, alert, static_cast<std::size_t>(n), ignored);
    }
}

void AsyncLogger::flushThreadLoop() {
    std::unique_ptr<FixedBuffer> newBuffer1;
    std::unique_ptr<FixedBuffer> newBuffer2;
    try {
        newBuffer1 = std::make_unique<FixedBuffer>(config_.bufferSize);
        newBuffer2 = std::make_unique<FixedBuffer>(config_.bufferSize);
    } catch (...) {
        // Proceed without preallocated spare buffers; recycled buffers will be reused.
    }

    std::vector<std::unique_ptr<FixedBuffer>> buffersToWrite;
    buffersToWrite.reserve(config_.maxPendingBuffers + 1);

    while (true) {
        bool shouldExit = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (pendingBuffers_.empty() && !stopping_) {
                cv_.wait_for(lock, config_.flushInterval, [this]() {
                    return stopping_ || !pendingBuffers_.empty();
                });
            }

            if (currentBuffer_ && !currentBuffer_->empty()) {
                pendingBuffers_.push_back(std::move(currentBuffer_));
                if (newBuffer1) {
                    currentBuffer_ = std::move(newBuffer1);
                } else {
                    try {
                        currentBuffer_ = std::make_unique<FixedBuffer>(config_.bufferSize);
                    } catch (...) {
                        currentBuffer_.reset();
                    }
                }
            } else if (!currentBuffer_ && newBuffer1) {
                currentBuffer_ = std::move(newBuffer1);
            }
            if (!nextBuffer_ && newBuffer2) {
                nextBuffer_ = std::move(newBuffer2);
            }

            buffersToWrite.swap(pendingBuffers_);
            shouldExit = stopping_ && buffersToWrite.empty() &&
                         (!currentBuffer_ || currentBuffer_->empty());
        }

        bool writeOk = true;
        for (std::size_t i = 0; i < buffersToWrite.size(); ++i) {
            const auto& buf = buffersToWrite[i];
            if (!buf || buf->empty()) {
                continue;
            }
            int err = 0;
            if (!writeAll(fd_, buf->data.get(), buf->used, err)) {
                std::uint64_t droppedBatch = 0;
                for (std::size_t j = i; j < buffersToWrite.size(); ++j) {
                    if (buffersToWrite[j]) {
                        droppedBatch += buffersToWrite[j]->lineCount;
                    }
                }
                recordDropped(droppedBatch);
                emitThrottledErrorAlert(err, droppedBatch);
                writeOk = false;
                break;
            }
        }

        if (writeOk) {
            const std::uint64_t dropped = pendingDropped_.exchange(0, std::memory_order_acq_rel);
            if (dropped > 0) {
                char summary[kMaxAllowedLineBytes];
                const std::size_t len = formatDroppedSummaryLine(
                    summary, config_.maxLineBytes, dropped, config_.useLocalTime);
                if (len > 0) {
                    int err = 0;
                    if (!writeAll(fd_, summary, len, err)) {
                        // Restore only pendingDropped_; totalDroppedLogs_ already includes these.
                        pendingDropped_.fetch_add(dropped, std::memory_order_acq_rel);
                        emitThrottledErrorAlert(err, dropped);
                    }
                }
            }
        }

        // Retain at most 2 empty buffers for reuse; immediately release excess to the heap.
        std::size_t recycled = 0;
        for (auto& buf : buffersToWrite) {
            if (!buf || recycled >= kMaxRecycleBuffers) {
                continue;
            }
            if (!newBuffer1) {
                buf->reset();
                newBuffer1 = std::move(buf);
                ++recycled;
            } else if (!newBuffer2) {
                buf->reset();
                newBuffer2 = std::move(buf);
                ++recycled;
            }
        }
        buffersToWrite.clear();

        if (shouldExit) {
            break;
        }
    }
}

} // namespace httpserver
