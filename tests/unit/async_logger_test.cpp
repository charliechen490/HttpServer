#include "common/error_utils.h"
#include "httpserver/log/async_logger.h"
#include "net/socket_ops.h"
#include "temp_dir_helper.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using httpserver::AsyncLogger;
using httpserver::AsyncLoggerConfig;
using httpserver::LogLevel;
using httpserver::LogMode;
using httpserver::test_util::TempDir;

std::string readFileText(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::vector<std::string> splitLines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, nl - start));
        start = nl + 1;
    }
    return lines;
}

std::uint64_t sumDroppedSummaryLines(const std::string& text) {
    static const std::regex kDroppedRe(R"(\[dropped ([0-9]+) log lines\])");
    std::uint64_t total = 0;
    auto begin = std::sregex_iterator(text.begin(), text.end(), kDroppedRe);
    auto end = std::sregex_iterator();
    for (auto it = begin; it != end; ++it) {
        total += std::stoull((*it)[1].str());
    }
    return total;
}

TEST(AsyncLoggerTest, ParsesAndFormatsLogLevels) {
    EXPECT_EQ(httpserver::logLevelToString(LogLevel::kDebug), "DEBUG");
    EXPECT_EQ(httpserver::logLevelToString(LogLevel::kInfo), "INFO");
    EXPECT_EQ(httpserver::logLevelToString(LogLevel::kWarn), "WARN");
    EXPECT_EQ(httpserver::logLevelToString(LogLevel::kError), "ERROR");
    EXPECT_EQ(httpserver::logLevelToString(LogLevel::kOff), "OFF");

    EXPECT_EQ(httpserver::parseLogLevel("debug"), LogLevel::kDebug);
    EXPECT_EQ(httpserver::parseLogLevel("INFO"), LogLevel::kInfo);
    EXPECT_EQ(httpserver::parseLogLevel("Warning"), LogLevel::kWarn);
    EXPECT_EQ(httpserver::parseLogLevel("eRrOr"), LogLevel::kError);
    EXPECT_EQ(httpserver::parseLogLevel("off"), LogLevel::kOff);
    EXPECT_EQ(httpserver::parseLogLevel("trace"), std::nullopt);
}

TEST(AsyncLoggerTest, ValidatesConfigAndRejectsInvalidRestart) {
    {
        AsyncLoggerConfig cfg;
        cfg.bufferSize = 128;
        AsyncLogger logger(cfg);
        std::string err;
        EXPECT_FALSE(logger.start(&err));
        EXPECT_FALSE(err.empty());
    }
    {
        AsyncLoggerConfig cfg;
        cfg.maxPendingBuffers = 0;
        AsyncLogger logger(cfg);
        EXPECT_FALSE(logger.start());
    }
    {
        AsyncLoggerConfig cfg;
        cfg.flushInterval = std::chrono::milliseconds(0);
        AsyncLogger logger(cfg);
        EXPECT_FALSE(logger.start());
    }
    {
        AsyncLoggerConfig cfg;
        cfg.bufferSize = 512;
        cfg.maxLineBytes = 512;
        AsyncLogger logger(cfg);
        EXPECT_FALSE(logger.start());
    }
    {
        AsyncLoggerConfig cfg;
        cfg.maxLineBytes = 63;
        AsyncLogger logger(cfg);
        EXPECT_FALSE(logger.start());
    }
    {
        AsyncLoggerConfig cfg;
        cfg.bufferSize = 16384;
        cfg.maxLineBytes = 8193;
        AsyncLogger logger(cfg);
        EXPECT_FALSE(logger.start());
    }
    {
        AsyncLoggerConfig cfg;
        cfg.filePath = "/nonexistent_dir_xyz/httpserver.log";
        AsyncLogger logger(cfg);
        std::string err;
        EXPECT_FALSE(logger.start(&err));
        EXPECT_FALSE(err.empty());
    }
    {
        AsyncLoggerConfig cfg;
        cfg.mode = LogMode::kSyncStderr;
        AsyncLogger logger(cfg);
        ASSERT_TRUE(logger.start());
        EXPECT_FALSE(logger.start());
        logger.stop();
        logger.stop(); // idempotent
        EXPECT_FALSE(logger.start());
    }
}

TEST(AsyncLoggerTest, SyncStderrFormatsLineFiltersLevelsSanitizesAndTruncates) {
    AsyncLoggerConfig cfg;
    cfg.mode = LogMode::kSyncStderr;
    cfg.minLevel = LogLevel::kInfo;
    cfg.maxLineBytes = 128;

    AsyncLogger logger(cfg);
    ASSERT_TRUE(logger.start());

    testing::internal::CaptureStderr();
    logger.debug("hidden debug");
    logger.info("hello\r\nforged [ERROR] line\x01\x7f" "tail");
    logger.setLevel(LogLevel::kError);
    logger.warn("filtered warn");
    logger.error(std::string(300, 'X'));
    logger.stop();
    logger.error("after stop must be ignored");
    const std::string output = testing::internal::GetCapturedStderr();

    const std::vector<std::string> lines = splitLines(output);
    ASSERT_EQ(lines.size(), 2U) << output;

    static const std::regex kLineFormat(
        R"(^\[[0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}\] \[[A-Z]+\] \[[0-9]+\] .*$)");
    EXPECT_TRUE(std::regex_match(lines[0], kLineFormat)) << lines[0];
    EXPECT_NE(lines[0].find("[INFO]"), std::string::npos);
    EXPECT_NE(lines[0].find("hello\\r\\nforged [ERROR] line  tail"), std::string::npos);
    EXPECT_EQ(lines[0].find('\r'), std::string::npos);

    EXPECT_TRUE(std::regex_match(lines[1], kLineFormat)) << lines[1];
    EXPECT_NE(lines[1].find("[ERROR]"), std::string::npos);
    EXPECT_EQ(lines[1].size() + 1, cfg.maxLineBytes); // +1 for '\n'
    EXPECT_GE(lines[1].size(), 3U);
    EXPECT_EQ(lines[1].substr(lines[1].size() - 3), "...");
}

TEST(AsyncLoggerTest, SanitizesLogFieldControlCharacters) {
    const std::string raw = std::string("a\rb\nc\0d\x1f" "e\x7f" "f", 11);
    EXPECT_EQ(httpserver::sanitizeLogField(raw), "a\\rb\\nc d e f");
}

TEST(AsyncLoggerTest, AsyncModeFlushesAllMessagesOnRaiiDestruction) {
    TempDir dir;
    ASSERT_TRUE(dir.valid());
    const std::string logPath = (dir.path() / "app.log").string();

    {
        AsyncLoggerConfig cfg;
        cfg.mode = LogMode::kAsync;
        cfg.minLevel = LogLevel::kDebug;
        cfg.filePath = logPath;
        cfg.bufferSize = 4096;
        cfg.maxPendingBuffers = 8;
        cfg.flushInterval = std::chrono::milliseconds(500);
        cfg.maxLineBytes = 512;

        AsyncLogger logger(cfg);
        ASSERT_TRUE(logger.start());

        constexpr int kThreads = 4;
        constexpr int kLinesPerThread = 200;
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&logger, t]() {
                for (int i = 0; i < kLinesPerThread; ++i) {
                    logger.info("t=" + std::to_string(t) + " i=" + std::to_string(i));
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
        EXPECT_EQ(logger.totalDroppedLogs(), 0U);
        // Destructor flushes remaining buffered lines and joins flush thread.
    }

    const std::string contents = readFileText(logPath);
    const std::vector<std::string> lines = splitLines(contents);
    EXPECT_EQ(lines.size(), 800U);
}

TEST(AsyncLoggerTest, DropsNonBlockinglyWhenQueueFullAndEmitsExactDroppedSummary) {
    TempDir dir;
    ASSERT_TRUE(dir.valid());
    const std::string fifoPath = (dir.path() / "stall.fifo").string();
    ASSERT_EQ(::mkfifo(fifoPath.c_str(), 0600), 0);

    // Open reader non-blocking first so writer open() never blocks.
    const int readFd = ::open(fifoPath.c_str(), O_RDONLY | O_NONBLOCK);
    ASSERT_GE(readFd, 0);
#ifdef F_SETPIPE_SZ
    (void)::fcntl(readFd, F_SETPIPE_SZ, 4096);
#endif

    // Pre-fill the pipe so the background flush thread blocks inside write().
    std::string filler(4096, 'Z');
    const int fillWriterFd = ::open(fifoPath.c_str(), O_WRONLY | O_NONBLOCK);
    ASSERT_GE(fillWriterFd, 0);
    while (::write(fillWriterFd, filler.data(), filler.size()) > 0) {
    }
    ::close(fillWriterFd);

    AsyncLoggerConfig cfg;
    cfg.mode = LogMode::kAsync;
    cfg.minLevel = LogLevel::kInfo;
    cfg.filePath = fifoPath;
    cfg.bufferSize = 512;
    cfg.maxPendingBuffers = 2;
    cfg.flushInterval = std::chrono::milliseconds(50);
    cfg.maxLineBytes = 256;

    AsyncLogger logger(cfg);
    ASSERT_TRUE(logger.start());

    // Push enough lines to stall the flush thread, fill pendingBuffers_, and trigger drops.
    const std::string payload(180, 'M');
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 400; ++i) {
        logger.info(payload);
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(2));
    const std::uint64_t droppedObserved = logger.totalDroppedLogs();
    EXPECT_GT(droppedObserved, 0U);

    // Drain the pipe concurrently while stopping the logger so flush thread unblocks and
    // emits the [dropped N log lines] summary via exchange(0, acq_rel).
    std::string captured;
    std::atomic<bool> stopDraining{false};
    std::thread drainThread([readFd, &captured, &stopDraining]() {
        char buf[4096];
        while (!stopDraining.load(std::memory_order_acquire)) {
            const ssize_t n = ::read(readFd, buf, sizeof(buf));
            if (n > 0) {
                captured.append(buf, static_cast<std::size_t>(n));
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        while (true) {
            const ssize_t n = ::read(readFd, buf, sizeof(buf));
            if (n > 0) {
                captured.append(buf, static_cast<std::size_t>(n));
            } else {
                break;
            }
        }
    });

    logger.stop();
    stopDraining.store(true, std::memory_order_release);
    drainThread.join();
    ::close(readFd);

    const std::uint64_t droppedTotal = logger.totalDroppedLogs();
    EXPECT_GE(droppedTotal, droppedObserved);
    const std::uint64_t summarized = sumDroppedSummaryLines(captured);
    EXPECT_EQ(summarized, droppedTotal) << "captured bytes=" << captured.size();
}

TEST(AsyncLoggerTest, HandlesDevFullEnospcWithoutSpinningAndThrottlesStderrAlerts) {
    if (::access("/dev/full", W_OK) != 0) {
        GTEST_SKIP() << "/dev/full is not writable in this environment";
    }

    AsyncLoggerConfig cfg;
    cfg.mode = LogMode::kAsync;
    cfg.minLevel = LogLevel::kInfo;
    cfg.filePath = "/dev/full";
    cfg.bufferSize = 512;
    cfg.maxPendingBuffers = 4;
    cfg.flushInterval = std::chrono::milliseconds(30);
    cfg.maxLineBytes = 256;
    cfg.errorAlertInterval = std::chrono::seconds(60);

    testing::internal::CaptureStderr();
    std::uint64_t dropped = 0;
    {
        AsyncLogger logger(cfg);
        ASSERT_TRUE(logger.start());
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 40; ++i) {
            logger.info("enospc-test-message-" + std::to_string(i));
            if (i % 8 == 7) {
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
        }
        logger.stop();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        EXPECT_LT(elapsed, std::chrono::seconds(5));
        dropped = logger.totalDroppedLogs();
    }
    const std::string stderrOut = testing::internal::GetCapturedStderr();

    EXPECT_EQ(dropped, 40U);
    std::size_t alertCount = 0;
    std::size_t pos = 0;
    while ((pos = stderrOut.find("[AsyncLogger] write error", pos)) != std::string::npos) {
        ++alertCount;
        ++pos;
    }
    EXPECT_EQ(alertCount, 1U) << stderrOut;
    EXPECT_NE(stderrOut.find(std::to_string(ENOSPC)), std::string::npos) << stderrOut;
}

TEST(AsyncLoggerTest, SharesInternalErrnoAndErrorHelpersWithNetworkLayer) {
    char buf[128]{};
    const std::string_view permView = httpserver::detail::formatErrno(EPERM, buf, sizeof(buf));
    EXPECT_FALSE(permView.empty());
    EXPECT_EQ(httpserver::detail::errnoToString(EPERM), permView);
    EXPECT_EQ(httpserver::detail::socket_ops::errnoToString(EPERM), permView);
    EXPECT_EQ(httpserver::detail::socket_ops::errnoToString(ENOENT),
              httpserver::detail::errnoToString(ENOENT));

    // Edge cases: zero-length or null buffer returns empty view safely without crashing.
    EXPECT_TRUE(httpserver::detail::formatErrno(EPERM, buf, 0).empty());
    EXPECT_TRUE(httpserver::detail::formatErrno(EPERM, nullptr, sizeof(buf)).empty());

    // setError handles both null and non-null outputs.
    httpserver::detail::setError(nullptr, "ignored");
    std::string out;
    httpserver::detail::setError(&out, "custom error");
    EXPECT_EQ(out, "custom error");
}

} // namespace
