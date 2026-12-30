#include "httpserver/build_info.h"
#include "httpserver/log/async_logger.h"
#include "httpserver/metrics/metrics.h"
#include "httpserver/metrics/metrics_handler.h"
#include "httpserver/middleware/access_log_middleware.h"
#include "httpserver/net/server.h"
#include "integration/http_test_helpers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using httpserver::AccessLogMiddleware;
using httpserver::AsyncLogger;
using httpserver::AsyncLoggerConfig;
using httpserver::HttpStatus;
using httpserver::LogLevel;
using httpserver::LogMode;
using httpserver::MetricsHandler;
using httpserver::MetricsSnapshot;
using httpserver::RequestContext;
using httpserver::Server;
using httpserver::ServerConfig;
using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::readHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;
using httpserver::test_util::waitForEof;
using httpserver::test_util::waitUntilActiveConnectionsZero;

struct TempDir {
    std::string path;

    TempDir() {
        char tmpl[] = "/tmp/httpserver_obs_test_XXXXXX";
        char* created = ::mkdtemp(tmpl);
        EXPECT_NE(created, nullptr);
        if (created != nullptr) {
            path = created;
        }
    }

    ~TempDir() {
        if (!path.empty()) {
            ::rmdir(path.c_str());
        }
    }
};

std::string readFileText(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

TEST(ObservabilityIntegrationTest, StartupLogIncludesBuildInfoAndAccessLogSanitizesUntrustedFields) {
    TempDir dir;
    const std::string logPath = dir.path + "/server.log";

    AsyncLoggerConfig logCfg;
    logCfg.mode = LogMode::kAsync;
    logCfg.minLevel = LogLevel::kInfo;
    logCfg.filePath = logPath;
    logCfg.flushInterval = std::chrono::milliseconds(50);

    // Outermost RAII lifetime: logger outlives Server and stops only after Server::wait().
    auto logger = std::make_shared<AsyncLogger>(logCfg);
    ASSERT_TRUE(logger->start());

    ServerConfig cfg;
    cfg.ioThreads = 0;
    cfg.logger = logger;
    Server server(cfg);
    ASSERT_TRUE(server.use(std::make_shared<AccessLogMiddleware>(logger, LogLevel::kInfo)));
    ASSERT_TRUE(server.Get("/items/:id", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(std::string(*ctx.params.get("id")));
    }));
    ASSERT_TRUE(server.start());

    {
        ScopedFd client(connectLoopback(server.boundPort()));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "GET /items/42 HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "User-Agent: test\tagent\r\n"
            "Connection: close\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "42");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);

    // Outermost barrier: flush remaining buffered logs and join flush thread.
    logger->stop();

    const std::string logText = readFileText(logPath);
    ::unlink(logPath.c_str());

    const std::string expectedBuild = httpserver::formatBuildInfo();
    EXPECT_NE(logText.find("server started | " + expectedBuild), std::string::npos) << logText;
    EXPECT_NE(logText.find("ioThreads=0"), std::string::npos) << logText;
    EXPECT_NE(logText.find("tls=off"), std::string::npos) << logText;
    EXPECT_NE(logText.find("access method=GET path=/items/42 status=200 latency_ms="),
              std::string::npos)
        << logText;
    EXPECT_NE(logText.find("ua=\"test agent\""), std::string::npos) << logText;
    EXPECT_EQ(logText.find('\r'), std::string::npos);
}

TEST(ObservabilityIntegrationTest, ConcurrentSubLoopsAccumulateMetricsAndExposePrometheusEndpoint) {
    ServerConfig cfg;
    cfg.ioThreads = 4;
    Server server(cfg);

    ASSERT_TRUE(server.Get("/ok", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    ASSERT_TRUE(server.Get("/redirect", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kFound);
        (void)ctx.response.setHeader("Location", "/ok");
        ctx.response.setBody("go");
    }));
    ASSERT_TRUE(server.Get("/err", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kInternalServerError);
        ctx.response.setBody("boom");
    }));
    ASSERT_TRUE(server.Get("/metrics", MetricsHandler(server)));
    ASSERT_TRUE(server.start());

    const std::uint16_t port = server.boundPort();
    std::atomic<bool> clientsDone{false};
    std::atomic<std::uint64_t> metricsFetches{0};

    constexpr int kClientThreads = 4;
    constexpr int kRoundsPerThread = 10;
    std::vector<std::thread> clients;
    clients.reserve(kClientThreads);

    for (int t = 0; t < kClientThreads; ++t) {
        clients.emplace_back([port]() {
            const char* paths[4] = {"/ok", "/redirect", "/missing", "/err"};
            for (int r = 0; r < kRoundsPerThread; ++r) {
                ScopedFd client(connectLoopback(port));
                ASSERT_GE(client.fd, 0);
                std::string carry;
                for (int p = 0; p < 4; ++p) {
                    const bool isLast = (p == 3);
                    std::string req = "GET ";
                    req += paths[p];
                    req += " HTTP/1.1\r\nHost: localhost\r\n";
                    if (isLast) {
                        req += "Connection: close\r\n";
                    }
                    req += "\r\n";
                    ASSERT_TRUE(sendAll(client.fd, req));
                    RawHttpResponse resp;
                    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
                }
                EXPECT_TRUE(waitForEof(client.fd));
            }
        });
    }

    std::vector<std::thread> observers;
    observers.reserve(2);
    for (int o = 0; o < 2; ++o) {
        observers.emplace_back([&server, &clientsDone, &metricsFetches, port, o]() {
            MetricsSnapshot prev;
            while (!clientsDone.load(std::memory_order_acquire)) {
                const MetricsSnapshot cur = server.metricsSnapshot();
                EXPECT_GE(cur.totalRequests, prev.totalRequests);
                EXPECT_GE(cur.totalBytesIn, prev.totalBytesIn);
                EXPECT_GE(cur.totalBytesOut, prev.totalBytesOut);
                EXPECT_GE(cur.status2xx, prev.status2xx);
                EXPECT_GE(cur.status3xx, prev.status3xx);
                EXPECT_GE(cur.status4xx, prev.status4xx);
                EXPECT_GE(cur.status5xx, prev.status5xx);
                prev = cur;

                if (o == 0) {
                    ScopedFd c(connectLoopback(port));
                    if (c.fd >= 0 &&
                        sendAll(c.fd,
                                "GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")) {
                        std::string carry;
                        RawHttpResponse resp;
                        if (readHttpResponse(c.fd, carry, true, resp)) {
                            metricsFetches.fetch_add(1, std::memory_order_relaxed);
                            EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"),
                                      std::string::npos);
                            EXPECT_NE(resp.headerBlock.find(
                                          "content-type: text/plain; version=0.0.4; charset=utf-8\r\n"),
                                      std::string::npos);
                        }
                        (void)waitForEof(c.fd);
                    }
                } else {
                    std::this_thread::yield();
                }
            }
        });
    }

    for (auto& th : clients) {
        th.join();
    }
    clientsDone.store(true, std::memory_order_release);
    for (auto& th : observers) {
        th.join();
    }

    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1500)));

    const std::uint64_t expectedPerClass = static_cast<std::uint64_t>(kClientThreads * kRoundsPerThread);
    const std::uint64_t fetches = metricsFetches.load(std::memory_order_relaxed);

    const MetricsSnapshot snap = server.metricsSnapshot();
    EXPECT_EQ(snap.status2xx, expectedPerClass + fetches);
    EXPECT_EQ(snap.status3xx, expectedPerClass);
    EXPECT_EQ(snap.status4xx, expectedPerClass);
    EXPECT_EQ(snap.status5xx, expectedPerClass);
    EXPECT_EQ(snap.totalRequests, snap.status2xx + snap.status3xx + snap.status4xx + snap.status5xx);
    EXPECT_GT(snap.totalBytesIn, 0U);
    EXPECT_GT(snap.totalBytesOut, 0U);
    EXPECT_EQ(snap.activeConnections, 0U);
    EXPECT_EQ(snap.outstandingWorkerTasks, 0U);
    EXPECT_EQ(snap.activeSessions, 0U);

    // Fetch /metrics one final time and inspect Prometheus exposition text.
    {
        ScopedFd c(connectLoopback(port));
        ASSERT_GE(c.fd, 0);
        ASSERT_TRUE(sendAll(
            c.fd, "GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(c.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find(
                      "content-type: text/plain; version=0.0.4; charset=utf-8\r\n"),
                  std::string::npos);
        EXPECT_NE(resp.headerBlock.find("cache-control: no-store\r\n"), std::string::npos);
        EXPECT_EQ(resp.body.rfind("# HELP ", 0), 0U) << resp.body;
        EXPECT_NE(resp.body.find("httpserver_requests_total "), std::string::npos);
        EXPECT_NE(resp.body.find("httpserver_responses_total{status_class=\"3xx\"} " +
                                 std::to_string(expectedPerClass) + "\n"),
                  std::string::npos);
        EXPECT_TRUE(waitForEof(c.fd));
    }

    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(ObservabilityIntegrationTest, RecordsHeaderBodyIdleWriteStallAndDrain503Metrics) {
    // 1. header, body, idle timeouts and 503 during drain.
    {
        ServerConfig cfg;
        cfg.ioThreads = 0;
        cfg.headerTimeout = std::chrono::milliseconds(120);
        cfg.bodyTimeout = std::chrono::milliseconds(120);
        cfg.idleTimeout = std::chrono::milliseconds(120);
        cfg.shutdownTimeout = std::chrono::milliseconds(300);
        cfg.drainTimeout = std::chrono::milliseconds(500);

        Server server(cfg);
        ASSERT_TRUE(server.Get("/ping", [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("pong");
        }));
        ASSERT_TRUE(server.Post("/upload", [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody(std::string(ctx.request.body()));
        }));
        ASSERT_TRUE(server.start());
        const std::uint16_t port = server.boundPort();

        // Header timeout.
        {
            ScopedFd client(connectLoopback(port));
            ASSERT_GE(client.fd, 0);
            ASSERT_TRUE(sendAll(client.fd, "GET /ping"));
            std::string carry;
            RawHttpResponse resp;
            ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
            EXPECT_NE(resp.headerBlock.find("408 Request Timeout"), std::string::npos);
            EXPECT_TRUE(waitForEof(client.fd));
        }

        // Body timeout.
        {
            ScopedFd client(connectLoopback(port));
            ASSERT_GE(client.fd, 0);
            ASSERT_TRUE(sendAll(
                client.fd,
                "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100\r\n\r\npart"));
            std::string carry;
            RawHttpResponse resp;
            ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
            EXPECT_NE(resp.headerBlock.find("408 Request Timeout"), std::string::npos);
            EXPECT_TRUE(waitForEof(client.fd));
        }

        // Idle timeout.
        {
            ScopedFd client(connectLoopback(port));
            ASSERT_GE(client.fd, 0);
            ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
            std::string carry;
            RawHttpResponse resp;
            ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
            EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
            EXPECT_TRUE(waitForEof(client.fd));
        }

        ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));

        // Drain 503 on in-progress partial request.
        const std::uint64_t bytesBeforeDrain = server.metricsSnapshot().totalBytesIn;
        ScopedFd drainClient(connectLoopback(port));
        ASSERT_GE(drainClient.fd, 0);
        ASSERT_TRUE(sendAll(drainClient.fd, "GET /ping"));
        // Deterministically wait until the server has read the partial request line.
        const auto readDeadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (server.metricsSnapshot().totalBytesIn == bytesBeforeDrain &&
               std::chrono::steady_clock::now() < readDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        ASSERT_GT(server.metricsSnapshot().totalBytesIn, bytesBeforeDrain);
        server.stop();

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(drainClient.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("503 Service Unavailable"), std::string::npos);
        EXPECT_TRUE(waitForEof(drainClient.fd));
        server.wait();

        const MetricsSnapshot snap = server.metricsSnapshot();
        EXPECT_EQ(snap.headerTimeouts, 1U);
        EXPECT_EQ(snap.bodyTimeouts, 1U);
        EXPECT_EQ(snap.idleTimeouts, 1U);
        EXPECT_EQ(snap.rejected503, 1U);
        EXPECT_EQ(snap.status2xx, 1U);
        EXPECT_EQ(snap.status4xx, 2U);
        EXPECT_EQ(snap.status5xx, 1U);
        EXPECT_EQ(snap.activeConnections, 0U);
    }

    // 2. writeStallTimeout on stalled 2 MiB response.
    {
        ServerConfig cfg;
        cfg.ioThreads = 1;
        cfg.writeStallTimeout = std::chrono::milliseconds(200);
        cfg.idleTimeout = std::chrono::milliseconds(5000);
        cfg.maxWriteBufferBytes = 4 * 1024 * 1024;

        Server server(cfg);
        const std::string blob2m(2 * 1024 * 1024, 'B');
        ASSERT_TRUE(server.Get("/blob2m", [&blob2m](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody(blob2m);
        }));
        ASSERT_TRUE(server.start());

        {
            ScopedFd client(connectLoopback(server.boundPort(), 4096));
            ASSERT_GE(client.fd, 0);
            ASSERT_TRUE(sendAll(client.fd, "GET /blob2m HTTP/1.1\r\nHost: localhost\r\n\r\n"));

            // Wait until the Sub Loop has adopted and processed the request before waiting
            // for activeConnections to drop back to 0 (avoids racing Main Loop accept).
            const auto admitDeadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
            while (server.metricsSnapshot().totalRequests == 0 &&
                   std::chrono::steady_clock::now() < admitDeadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            ASSERT_GE(server.metricsSnapshot().totalRequests, 1U);
            ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1500)));
        }

        server.stop();
        server.wait();
        const MetricsSnapshot snap = server.metricsSnapshot();
        EXPECT_EQ(snap.writeStallTimeouts, 1U);
        EXPECT_EQ(snap.activeConnections, 0U);
    }
}

TEST(ObservabilityIntegrationTest, BurstLoggingUnderMultiLoopPreservesMonotonicDroppedLogsInSnapshot) {
    TempDir dir;
    const std::string fifoPath = dir.path + "/burst.fifo";
    ASSERT_EQ(::mkfifo(fifoPath.c_str(), 0600), 0);

    const int readFd = ::open(fifoPath.c_str(), O_RDONLY | O_NONBLOCK);
    ASSERT_GE(readFd, 0);
#ifdef F_SETPIPE_SZ
    (void)::fcntl(readFd, F_SETPIPE_SZ, 4096);
#endif
    const int fillFd = ::open(fifoPath.c_str(), O_WRONLY | O_NONBLOCK);
    ASSERT_GE(fillFd, 0);
    const std::string filler(4096, 'Q');
    while (::write(fillFd, filler.data(), filler.size()) > 0) {
    }
    ::close(fillFd);

    AsyncLoggerConfig logCfg;
    logCfg.mode = LogMode::kAsync;
    logCfg.minLevel = LogLevel::kInfo;
    logCfg.filePath = fifoPath;
    logCfg.bufferSize = 512;
    logCfg.maxPendingBuffers = 2;
    logCfg.flushInterval = std::chrono::milliseconds(30);
    logCfg.maxLineBytes = 256;

    auto logger = std::make_shared<AsyncLogger>(logCfg);
    ASSERT_TRUE(logger->start());

    ServerConfig cfg;
    cfg.ioThreads = 2;
    cfg.logger = logger;
    Server server(cfg);
    ASSERT_TRUE(server.use(std::make_shared<AccessLogMiddleware>(logger, LogLevel::kInfo)));
    ASSERT_TRUE(server.Get("/burst", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    ASSERT_TRUE(server.start());

    std::atomic<bool> done{false};
    std::thread observer([&server, &done]() {
        std::uint64_t prevDropped = 0;
        while (!done.load(std::memory_order_acquire)) {
            const std::uint64_t cur = server.metricsSnapshot().totalDroppedLogs;
            EXPECT_GE(cur, prevDropped);
            prevDropped = cur;
            std::this_thread::yield();
        }
    });

    const std::string longUa(150, 'U');
    std::vector<std::thread> clients;
    for (int t = 0; t < 2; ++t) {
        clients.emplace_back([&server, &longUa]() {
            ScopedFd c(connectLoopback(server.boundPort()));
            ASSERT_GE(c.fd, 0);
            std::string carry;
            for (int i = 0; i < 60; ++i) {
                std::string req = "GET /burst HTTP/1.1\r\nHost: localhost\r\nUser-Agent: ";
                req += longUa;
                req += "\r\n";
                if (i == 59) {
                    req += "Connection: close\r\n";
                }
                req += "\r\n";
                ASSERT_TRUE(sendAll(c.fd, req));
                RawHttpResponse resp;
                ASSERT_TRUE(readHttpResponse(c.fd, carry, true, resp));
                EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
            }
            EXPECT_TRUE(waitForEof(c.fd));
        });
    }

    for (auto& th : clients) {
        th.join();
    }
    done.store(true, std::memory_order_release);
    observer.join();

    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1500)));
    server.stop();
    server.wait();

    // Drain FIFO so logger->stop() unblocks and flushes final summary cleanly.
    std::atomic<bool> stopDrain{false};
    std::thread drainer([readFd, &stopDrain]() {
        char buf[4096];
        while (!stopDrain.load(std::memory_order_acquire)) {
            if (::read(readFd, buf, sizeof(buf)) <= 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    });

    logger->stop();
    stopDrain.store(true, std::memory_order_release);
    drainer.join();
    ::close(readFd);
    ::unlink(fifoPath.c_str());

    const MetricsSnapshot snap = server.metricsSnapshot();
    EXPECT_GT(snap.totalDroppedLogs, 0U);
    EXPECT_EQ(snap.totalDroppedLogs, logger->totalDroppedLogs());
    EXPECT_EQ(snap.activeConnections, 0U);
}

} // namespace
