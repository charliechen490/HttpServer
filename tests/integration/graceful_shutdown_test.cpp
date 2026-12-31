#include "httpserver/log/async_logger.h"
#include "httpserver/middleware/access_log_middleware.h"
#include "httpserver/net/server.h"
#include "httpserver/net/signal_bridge.h"
#include "integration/http_test_helpers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <future>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using httpserver::AccessLogMiddleware;
using httpserver::AsyncLogger;
using httpserver::AsyncLoggerConfig;
using httpserver::ExecMode;
using httpserver::HttpStatus;
using httpserver::LogLevel;
using httpserver::LogMode;
using httpserver::MetricsSnapshot;
using httpserver::RequestContext;
using httpserver::Server;
using httpserver::ServerConfig;
using httpserver::SignalBridge;
using httpserver::SignalWaitResult;
using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::readHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;
using httpserver::test_util::waitForEof;

struct TempDir {
    std::string path;

    TempDir() {
        char tmpl[] = "/tmp/httpserver_shutdown_test_XXXXXX";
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

bool waitUntilBytesInAtLeast(const Server& server,
                             std::uint64_t expectedBytes,
                             std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (server.metricsSnapshot().totalBytesIn >= expectedBytes) {
            return true;
        }
        std::this_thread::yield();
    }
    return server.metricsSnapshot().totalBytesIn >= expectedBytes;
}

bool waitUntilActiveConnectionsZero(const Server& server,
                                    std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (server.activeConnections() == 0) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return server.activeConnections() == 0;
}

std::atomic<int> gShutdownSignalWriteFd{-1};

void shutdownSignalHandler(int signum) {
    SignalBridge::writeSignalByte(gShutdownSignalWriteFd.load(std::memory_order_relaxed), signum);
}

void runSlowHandlerDrainTest(std::size_t ioThreads) {
    std::promise<void> startedPromise;
    auto startedFuture = startedPromise.get_future();
    std::promise<void> releasePromise;
    auto releaseFuture = releasePromise.get_future().share();
    std::atomic<int> queuedTaskRan{0};
    std::atomic<int> lateHandlerFinished{0};

    ServerConfig cfg;
    cfg.ioThreads = ioThreads;
    cfg.workerThreads = 1;
    cfg.maxOutstandingTasks = 2;
    cfg.drainTimeout = std::chrono::milliseconds(300);
    // Disable workerTimeout so drainDeadline (300ms) governs network close.
    cfg.workerTimeout = std::chrono::milliseconds(0);

    Server server(cfg);
    ASSERT_TRUE(server.Get(
        "/slow",
        [&](RequestContext& ctx) {
            startedPromise.set_value();
            releaseFuture.wait();
            lateHandlerFinished.store(1, std::memory_order_release);
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("too-late");
        },
        ExecMode::kWorkerPool));
    ASSERT_TRUE(server.Get(
        "/queued",
        [&](RequestContext& ctx) {
            queuedTaskRan.fetch_add(1, std::memory_order_relaxed);
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("should-be-dropped");
        },
        ExecMode::kWorkerPool));
    ASSERT_TRUE(server.start());

    const std::uint16_t port = server.boundPort();
    ScopedFd slowClient(connectLoopback(port, 0, 5));
    ASSERT_GE(slowClient.fd, 0);
    ASSERT_TRUE(sendAll(
        slowClient.fd,
        "GET /slow HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n"));

    ASSERT_EQ(startedFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Enqueue a second task while the single worker thread is blocked in /slow.
    ScopedFd queuedClient(connectLoopback(port, 0, 5));
    ASSERT_GE(queuedClient.fd, 0);
    ASSERT_TRUE(sendAll(
        queuedClient.fd,
        "GET /queued HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n"));
    const auto queueDeadline = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < queueDeadline &&
           server.metricsSnapshot().outstandingWorkerTasks < 2) {
        std::this_thread::yield();
    }
    ASSERT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 2U);

    const auto stopAt = Clock::now();
    server.stop();

    // Network must close at drainDeadline even while the slow handler is still blocked.
    EXPECT_TRUE(waitForEof(slowClient.fd));
    EXPECT_TRUE(waitForEof(queuedClient.fd));
    const auto closeElapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stopAt);
    EXPECT_GE(closeElapsed.count(), 200);
    EXPECT_LT(closeElapsed.count(), 1500);

    // New connections must be rejected once Main Loop closed listenFd.
    EXPECT_LT(connectLoopback(port, 0, 1), 0);

    // Active connections reach 0 while the blocked worker still holds its quota slot.
    EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    EXPECT_GE(server.metricsSnapshot().outstandingWorkerTasks, 1U);

    // Join runs on this external lifecycle thread while EventLoops remain alive to
    // discard late worker results and return remaining Offload Quota.
    std::thread waiter([&]() { server.wait(); });
    releasePromise.set_value();
    waiter.join();

    EXPECT_EQ(lateHandlerFinished.load(std::memory_order_acquire), 1);
    EXPECT_EQ(queuedTaskRan.load(std::memory_order_acquire), 0);
    const MetricsSnapshot finalSnap = server.metricsSnapshot();
    EXPECT_EQ(finalSnap.activeConnections, 0U);
    EXPECT_EQ(finalSnap.outstandingWorkerTasks, 0U);
}

TEST(GracefulShutdownTest, SingleLoopDrainsOnTimeDiscardsLateResultAndDropsQueuedTask) {
    runSlowHandlerDrainTest(0);
}

TEST(GracefulShutdownTest, MultiSubLoopDrainsOnTimeDiscardsLateResultAndDropsQueuedTask) {
    runSlowHandlerDrainTest(2);
}

TEST(GracefulShutdownTest, UnparsedPipelinedRequestAfterWorkerDrainsWithout503) {
    std::promise<void> startedPromise;
    auto startedFuture = startedPromise.get_future();
    std::promise<void> releasePromise;
    auto releaseFuture = releasePromise.get_future().share();
    std::atomic<int> secondHandlerCalls{0};

    ServerConfig cfg;
    cfg.ioThreads = 1;
    cfg.workerThreads = 1;
    cfg.drainTimeout = std::chrono::milliseconds(2000);

    Server server(cfg);
    ASSERT_TRUE(server.Get(
        "/slow",
        [&](RequestContext& ctx) {
            startedPromise.set_value();
            releaseFuture.wait();
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("first");
        },
        ExecMode::kWorkerPool));
    ASSERT_TRUE(server.Get("/second", [&](RequestContext& ctx) {
        secondHandlerCalls.fetch_add(1, std::memory_order_relaxed);
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("second");
    }));
    ASSERT_TRUE(server.start());

    ScopedFd client(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(client.fd, 0);
    ASSERT_TRUE(sendAll(
        client.fd,
        "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "GET /second HTTP/1.1\r\nHost: localhost\r\n\r\n"));

    ASSERT_EQ(startedFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    server.stop();
    releasePromise.set_value();

    std::string carry;
    RawHttpResponse resp;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
    EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
    EXPECT_EQ(resp.body, "first");
    EXPECT_TRUE(waitForEof(client.fd));
    client.reset();
    EXPECT_EQ(carry.find("503"), std::string::npos);
    EXPECT_EQ(secondHandlerCalls.load(std::memory_order_acquire), 0);

    const auto waitStart = Clock::now();
    server.wait();
    EXPECT_LT(Clock::now() - waitStart, std::chrono::milliseconds(1000));
    EXPECT_EQ(server.activeConnections(), 0U);
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
}

TEST(GracefulShutdownTest, UnparsedPipelinedRequestAfterIoLoopBatchDrainsWithout503) {
    std::atomic<int> calls{0};

    ServerConfig cfg;
    cfg.ioThreads = 0;
    cfg.drainTimeout = std::chrono::milliseconds(2000);

    Server server(cfg);
    ASSERT_TRUE(server.Get("/ping", [&](RequestContext& ctx) {
        const int n = calls.fetch_add(1, std::memory_order_relaxed) + 1;
        // kMaxLocalRequestsPerRound is 16; trigger stop on the 16th request so #17
        // remains unparsed in appInputBuffer_ with parser_ reset at initial state.
        if (n == 16) {
            server.stop();
        }
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    ASSERT_TRUE(server.start());

    std::string batch;
    for (int i = 0; i < 17; ++i) {
        batch.append("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
    }

    ScopedFd client(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(client.fd, 0);
    ASSERT_TRUE(sendAll(client.fd, batch));

    std::string carry;
    for (int i = 0; i < 16; ++i) {
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp)) << "index=" << i;
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "ok");
    }
    EXPECT_TRUE(waitForEof(client.fd));
    client.reset();
    EXPECT_EQ(carry.find("503"), std::string::npos);
    EXPECT_EQ(calls.load(std::memory_order_acquire), 16);

    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(GracefulShutdownTest, HalfParsedUndispatchedRequestReturns503AndSuppresses100Continue) {
    ServerConfig cfg;
    cfg.ioThreads = 1;
    cfg.drainTimeout = std::chrono::milliseconds(1000);

    Server server(cfg);
    ASSERT_TRUE(server.Post("/upload", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("uploaded");
    }));
    ASSERT_TRUE(server.start());

    // Case 1: partial request line.
    const std::string partialReqLine = "GET /incomplete";
    ScopedFd c1(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(c1.fd, 0);
    ASSERT_TRUE(sendAll(c1.fd, partialReqLine));
    ASSERT_TRUE(waitUntilBytesInAtLeast(
        server, partialReqLine.size(), std::chrono::seconds(2)));

    // Case 2: partial headers followed by Expect: 100-continue sent during drain.
    const std::string partialExpectHeaders =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n";
    ScopedFd c2(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(c2.fd, 0);
    ASSERT_TRUE(sendAll(c2.fd, partialExpectHeaders));
    ASSERT_TRUE(waitUntilBytesInAtLeast(
        server,
        partialReqLine.size() + partialExpectHeaders.size(),
        std::chrono::seconds(2)));

    server.stop();

    // Wait for c1 to observe the drain 503 first so the single Sub Loop is
    // guaranteed to have published draining_ before c2 sends Expect: 100-continue.
    std::string carry1;
    RawHttpResponse resp1;
    ASSERT_TRUE(readHttpResponse(c1.fd, carry1, true, resp1));
    EXPECT_NE(resp1.headerBlock.find("HTTP/1.1 503 Service Unavailable\r\n"),
              std::string::npos);
    EXPECT_NE(resp1.headerBlock.find("connection: close\r\n"), std::string::npos);
    EXPECT_TRUE(waitForEof(c1.fd));
    c1.reset();

    // Attempt to complete headers with Expect: 100-continue after drain is active.
    (void)sendAll(c2.fd, "Expect: 100-continue\r\n\r\n");

    std::string carry2;
    RawHttpResponse resp2;
    ASSERT_TRUE(readHttpResponse(c2.fd, carry2, true, resp2));
    EXPECT_EQ(resp2.headerBlock.find("100 Continue"), std::string::npos);
    EXPECT_NE(resp2.headerBlock.find("HTTP/1.1 503 Service Unavailable\r\n"),
              std::string::npos);
    EXPECT_NE(resp2.headerBlock.find("connection: close\r\n"), std::string::npos);
    EXPECT_TRUE(waitForEof(c2.fd));
    c2.reset();

    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(GracefulShutdownTest, RepeatedConcurrentStopIsIdempotentAndDoesNotExtendDeadline) {
    std::promise<void> startedPromise;
    auto startedFuture = startedPromise.get_future();
    std::promise<void> releasePromise;
    auto releaseFuture = releasePromise.get_future().share();

    ServerConfig cfg;
    cfg.ioThreads = 2;
    cfg.workerThreads = 1;
    cfg.drainTimeout = std::chrono::milliseconds(300);
    cfg.workerTimeout = std::chrono::milliseconds(0);

    Server server(cfg);
    ASSERT_TRUE(server.Get(
        "/slow",
        [&](RequestContext& ctx) {
            startedPromise.set_value();
            releaseFuture.wait();
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("late");
        },
        ExecMode::kWorkerPool));
    ASSERT_TRUE(server.start());

    ScopedFd client(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(client.fd, 0);
    ASSERT_TRUE(sendAll(
        client.fd,
        "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(startedFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    const auto start = Clock::now();
    std::vector<std::thread> stoppers;
    for (int i = 0; i < 6; ++i) {
        stoppers.emplace_back([&]() { server.stop(); });
    }
    // Issue another wave of stop() calls partway through the drain window.
    std::thread lateStopper([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        server.stop();
        server.stop();
    });

    EXPECT_TRUE(waitForEof(client.fd));
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    EXPECT_GE(elapsed.count(), 200);
    EXPECT_LT(elapsed.count(), 1200);

    for (std::thread& t : stoppers) {
        t.join();
    }
    lateStopper.join();

    releasePromise.set_value();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
}

TEST(GracefulShutdownTest, DecoupledSignalBridgeTriggersGracefulStop) {
    SignalBridge signals;
    ASSERT_TRUE(signals.init());

    gShutdownSignalWriteFd.store(signals.writeFd(), std::memory_order_release);
    struct sigaction sa{};
    sa.sa_handler = shutdownSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    struct sigaction oldSa{};
    ASSERT_EQ(::sigaction(SIGUSR1, &sa, &oldSa), 0);

    std::promise<void> startedPromise;
    auto startedFuture = startedPromise.get_future();
    std::promise<void> releasePromise;
    auto releaseFuture = releasePromise.get_future().share();

    ServerConfig cfg;
    cfg.ioThreads = 1;
    cfg.workerThreads = 1;
    cfg.drainTimeout = std::chrono::milliseconds(1500);

    Server server(cfg);
    ASSERT_TRUE(server.Get(
        "/work",
        [&](RequestContext& ctx) {
            startedPromise.set_value();
            releaseFuture.wait();
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("done-via-signal");
        },
        ExecMode::kWorkerPool));
    ASSERT_TRUE(server.start());

    int receivedSig = -1;
    std::thread signalWatcher([&]() {
        if (signals.wait(std::chrono::seconds(5), &receivedSig) ==
            SignalWaitResult::kSignaled) {
            server.stop();
        }
    });

    ScopedFd client(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(client.fd, 0);
    ASSERT_TRUE(sendAll(client.fd, "GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(startedFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    ASSERT_EQ(::kill(::getpid(), SIGUSR1), 0);
    signalWatcher.join();
    EXPECT_EQ(receivedSig, SIGUSR1);

    releasePromise.set_value();

    std::string carry;
    RawHttpResponse resp;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
    EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_EQ(resp.body, "done-via-signal");
    EXPECT_TRUE(waitForEof(client.fd));
    client.reset();

    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);

    EXPECT_EQ(::sigaction(SIGUSR1, &oldSa, nullptr), 0);
    gShutdownSignalWriteFd.store(-1, std::memory_order_release);
    signals.close();
}

TEST(GracefulShutdownTest, OutermostAsyncLoggerFlushesAllLogsAfterServerTeardown) {
    TempDir dir;
    const std::string logPath = dir.path + "/graceful.log";

    AsyncLoggerConfig logCfg;
    logCfg.mode = LogMode::kAsync;
    logCfg.minLevel = LogLevel::kInfo;
    logCfg.filePath = logPath;
    logCfg.flushInterval = std::chrono::milliseconds(50);

    // Outermost RAII lifetime: logger outlives Server and stops only after Server::wait().
    auto logger = std::make_shared<AsyncLogger>(logCfg);
    ASSERT_TRUE(logger->start());

    ServerConfig cfg;
    cfg.ioThreads = 1;
    cfg.workerThreads = 1;
    cfg.drainTimeout = std::chrono::milliseconds(1500);
    cfg.logger = logger;

    {
        Server server(cfg);
        ASSERT_TRUE(server.use(std::make_shared<AccessLogMiddleware>(logger, LogLevel::kInfo)));
        ASSERT_TRUE(server.Get(
            "/logged",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("ok");
            },
            ExecMode::kWorkerPool));
        ASSERT_TRUE(server.start());

        ScopedFd client(connectLoopback(server.boundPort(), 0, 5));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "GET /logged HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_EQ(resp.body, "ok");
        EXPECT_TRUE(waitForEof(client.fd));
        client.reset();

        server.stop();
        server.wait();
        EXPECT_EQ(server.activeConnections(), 0U);
        EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
    }

    // Outermost teardown barrier: flush remaining buffered logs and join flush thread.
    logger->stop();
    EXPECT_EQ(logger->totalDroppedLogs(), 0U);

    const std::string content = readFileText(logPath);
    EXPECT_NE(content.find("server started"), std::string::npos);
    EXPECT_NE(content.find("/logged"), std::string::npos);

    ::unlink(logPath.c_str());
}

void runWaitBeforeStopTest(std::size_t ioThreads, std::size_t workerThreads) {
    ServerConfig cfg;
    cfg.ioThreads = ioThreads;
    cfg.workerThreads = workerThreads;
    cfg.drainTimeout = std::chrono::milliseconds(500);

    Server server(cfg);
    ASSERT_TRUE(server.Get("/hello", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("hi");
    }));
    ASSERT_TRUE(server.start());

    std::promise<void> waiterStarted;
    auto waiterStartedFuture = waiterStarted.get_future();
    std::thread waiter([&]() {
        waiterStarted.set_value();
        server.wait();
    });
    ASSERT_EQ(waiterStartedFuture.wait_for(std::chrono::seconds(2)),
              std::future_status::ready);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    ScopedFd client(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(client.fd, 0);
    ASSERT_TRUE(sendAll(
        client.fd,
        "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    std::string carry;
    RawHttpResponse resp;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
    EXPECT_EQ(resp.body, "hi");
    EXPECT_TRUE(waitForEof(client.fd));
    client.reset();

    server.stop();
    waiter.join();

    EXPECT_EQ(server.activeConnections(), 0U);
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
}

TEST(GracefulShutdownTest, WaitCalledBeforeStopWorksWithoutWorkers) {
    runWaitBeforeStopTest(1, 0);
}

TEST(GracefulShutdownTest, WaitCalledBeforeStopWorksWithWorkers) {
    runWaitBeforeStopTest(1, 2);
}

TEST(GracefulShutdownTest, ConcurrentWaitCallsAllBlockUntilFullReclamation) {
    std::promise<void> startedPromise;
    auto startedFuture = startedPromise.get_future();
    std::promise<void> releasePromise;
    auto releaseFuture = releasePromise.get_future().share();

    ServerConfig cfg;
    cfg.ioThreads = 2;
    cfg.workerThreads = 1;
    cfg.drainTimeout = std::chrono::milliseconds(200);
    cfg.workerTimeout = std::chrono::milliseconds(0);

    Server server(cfg);
    // Declared after `server` so early ASSERT failure still unblocks the worker before ~Server().
    struct ReleaseGuard {
        std::promise<void>& promise;
        bool released = false;
        void release() {
            if (!released) {
                released = true;
                promise.set_value();
            }
        }
        ~ReleaseGuard() { release(); }
    } releaseGuard{releasePromise};

    ASSERT_TRUE(server.Get(
        "/slow",
        [&](RequestContext& ctx) {
            startedPromise.set_value();
            releaseFuture.wait();
            ctx.response.setStatus(HttpStatus::kOk);
        },
        ExecMode::kWorkerPool));
    ASSERT_TRUE(server.start());

    ScopedFd client(connectLoopback(server.boundPort(), 0, 5));
    ASSERT_GE(client.fd, 0);
    ASSERT_TRUE(sendAll(client.fd, "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(startedFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    struct Waiter {
        std::promise<void> started;
        std::future<void> startedFuture = started.get_future();
        std::promise<void> done;
        std::future<void> doneFuture = done.get_future();
        httpserver::MetricsSnapshot metricsAtReturn;
        std::thread thread;
    };
    Waiter waiters[2];
    for (Waiter& w : waiters) {
        w.thread = std::thread([&server, &w]() {
            w.started.set_value();
            server.wait();
            w.metricsAtReturn = server.metricsSnapshot();
            w.done.set_value();
        });
    }
    for (Waiter& w : waiters) {
        EXPECT_EQ(w.startedFuture.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    }
    // Each caller must remain blocked while the worker runs, even before stop().
    for (Waiter& w : waiters) {
        EXPECT_EQ(w.doneFuture.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    }

    std::thread stopper([&]() { server.stop(); });
    stopper.join();

    // Drain window (200ms) elapses while the Worker is still blocked: neither wait() may
    // return before every background thread (Worker included) is reclaimed.
    EXPECT_TRUE(waitForEof(client.fd));
    for (Waiter& w : waiters) {
        EXPECT_EQ(w.doneFuture.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
    }

    releaseGuard.release();
    for (Waiter& w : waiters) {
        EXPECT_EQ(w.doneFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        w.thread.join();
        EXPECT_EQ(w.metricsAtReturn.activeConnections, 0U);
        EXPECT_EQ(w.metricsAtReturn.outstandingWorkerTasks, 0U);
    }
}

} // namespace
