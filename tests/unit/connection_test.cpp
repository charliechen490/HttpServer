#include "httpserver/http/request_context.h"
#include "httpserver/middleware/middleware.h"
#include "httpserver/router/router.h"
#include "httpserver/transport/transport.h"
#include "metrics/loop_metrics.h"
#include "net/connection.h"
#include "net/epoll_poller.h"
#include "unit/fake_connection_host.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <memory>
#include <string>

namespace {

using httpserver::ConnId;
using httpserver::ExecMode;
using httpserver::HttpMethod;
using httpserver::HttpStatus;
using httpserver::kFirstConnId;
using httpserver::MiddlewareChain;
using httpserver::PlainTransport;
using httpserver::RequestContext;
using httpserver::Router;
using httpserver::ServerConfig;
using httpserver::detail::Connection;
using httpserver::detail::kEventErr;
using httpserver::detail::kEventRdHup;
using httpserver::detail::kEventRead;
using httpserver::detail::kEventWrite;
using httpserver::detail::LoopMetrics;
using httpserver::test_util::FakeConnectionHost;

constexpr std::uint32_t kInitialEvents = kEventRead | kEventRdHup;

class PlainConnectionHarness {
public:
    explicit PlainConnectionHarness(ServerConfig cfg = ServerConfig{})
        : config(std::move(cfg)) {}

    void init(ConnId id = kFirstConnId) {
        router.freeze();
        ASSERT_TRUE(middleware.freeze());
        auto hostPtr = std::make_unique<FakeConnectionHost>(kInitialEvents);
        host = hostPtr.get();
        conn = std::make_unique<Connection>(
            id,
            std::move(hostPtr),
            std::make_unique<PlainTransport>(),
            kInitialEvents,
            config,
            router,
            middleware,
            metrics);
        host->bindCloseHandler([c = conn.get()]() noexcept {
            c->markClosedAndCloseChannel();
        });
    }

    ServerConfig config;
    Router router;
    MiddlewareChain middleware;
    LoopMetrics metrics;
    FakeConnectionHost* host = nullptr;
    std::unique_ptr<Connection> conn;
};

TEST(ConnectionUnitTest, PlainKeepAliveRoundTripAndGracefulClose) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(5000);
    h.config.shutdownTimeout = std::chrono::milliseconds(2000);
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/ping", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("pong");
    }));
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kPost, "/echo", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(std::string(ctx.request.body()));
    }));
    h.init();

    const auto t0 = h.host->now();
    h.conn->start();
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);
    EXPECT_EQ(h.conn->epollEvents(), kInitialEvents);

    // 1. First Keep-Alive request.
    h.host->advance(std::chrono::milliseconds(500));
    h.host->pushInbound("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);

    const std::string resp1 = h.host->takeOutbound();
    EXPECT_NE(resp1.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp1.find("connection: keep-alive\r\n"), std::string::npos);
    EXPECT_NE(resp1.find("\r\n\r\npong"), std::string::npos);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_FALSE(h.host->writeShutdown());
    EXPECT_FALSE(h.host->channelClosed());
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), h.host->now() + h.config.idleTimeout);

    // 2. Second request requests Connection: close -> enters kClosing after output drains.
    h.host->advance(std::chrono::milliseconds(100));
    h.host->pushInbound(
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n"
        "Connection: close\r\n\r\nhello");
    h.conn->handleEvent(kEventRead);

    const std::string resp2 = h.host->takeOutbound();
    EXPECT_NE(resp2.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp2.find("connection: close\r\n"), std::string::npos);
    EXPECT_NE(resp2.find("\r\n\r\nhello"), std::string::npos);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_TRUE(h.host->writeShutdown());
    EXPECT_EQ(h.host->interestEvents(), kEventRead | kEventRdHup);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), h.host->now() + h.config.shutdownTimeout);

    // 3. Trailing peer bytes in kClosing take zero-copy discardWire() path until EOF.
    h.host->pushInbound("trailing-bytes");
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_GE(h.host->discardWireCalls(), 1U);
    EXPECT_EQ(h.host->totalDiscardedBytes(), 14U);

    h.host->pushInboundEof();
    h.conn->handleEvent(kEventRead | kEventRdHup);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->closeRequested());
    EXPECT_TRUE(h.host->channelClosed());
    EXPECT_FALSE(h.host->activeTimer().has_value());
    EXPECT_EQ(h.metrics.status2xx.load(), 2U);
}

TEST(ConnectionUnitTest, ClosePathsReleaseChannelAndAreIdempotent) {
    PlainConnectionHarness h;
    h.init();
    h.conn->start();
    ASSERT_TRUE(h.host->activeTimer().has_value());

    h.conn->handleEvent(kEventErr);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_EQ(h.host->closeRequestCalls(), 1U);
    EXPECT_EQ(h.host->closeChannelCalls(), 1U);
    EXPECT_FALSE(h.host->activeTimer().has_value());

    const std::size_t setCallsAfterClose = h.host->setTimerCalls();
    const std::size_t cancelCallsAfterClose = h.host->cancelTimerCalls();

    // Subsequent events, closeNow(), and timer callbacks are strict no-ops.
    h.conn->closeNow();
    h.conn->handleEvent(kEventRead | kEventWrite);
    h.conn->onTimerExpired(h.host->now());
    EXPECT_EQ(h.host->closeRequestCalls(), 1U);
    EXPECT_EQ(h.host->closeChannelCalls(), 1U);
    EXPECT_EQ(h.host->setTimerCalls(), setCallsAfterClose);
    EXPECT_EQ(h.host->cancelTimerCalls(), cancelCallsAfterClose);
}

TEST(ConnectionUnitTest, WriteBackpressureResumeAndWriteErrorClose) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/data", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("0123456789abcdef");
    }));
    h.init();
    h.conn->start();

    // Block writes so the response queues and enables kEventWrite.
    h.host->setBlockWrites(true);
    h.host->pushInbound("GET /data HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_TRUE(h.host->outboundView().empty());
    EXPECT_NE(h.host->interestEvents() & kEventWrite, 0U);
    EXPECT_GT(h.conn->totalOutboundPending(), 0U);

    // Unblock with small per-call write cap and drive kEventWrite to completion.
    h.host->setBlockWrites(false);
    h.host->setMaxBytesPerWriteCall(12);
    h.conn->handleEvent(kEventWrite);
    EXPECT_EQ(h.conn->totalOutboundPending(), 0U);
    EXPECT_EQ(h.host->interestEvents() & kEventWrite, 0U);
    const std::string resp = h.host->takeOutbound();
    EXPECT_NE(resp.find("\r\n\r\n0123456789abcdef"), std::string::npos);

    // Write error immediately closes connection and releases channel.
    h.host->setNextWriteError(EPIPE);
    h.host->pushInbound("GET /data HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->channelClosed());
}

TEST(ConnectionUnitTest, InterestUpdateFailureClosesSynchronously) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/slow-write", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("payload");
    }));
    h.init();
    h.conn->start();

    h.host->setBlockWrites(true);
    h.host->setFailNextInterestUpdate(true);
    h.host->pushInbound("GET /slow-write HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);

    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->closeRequested());
    EXPECT_TRUE(h.host->channelClosed());
}

TEST(ConnectionUnitTest, WorkerSubmissionSeamAndCloseCancelsInFlightTask) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(
        HttpMethod::kGet,
        "/compute",
        [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("done");
        },
        ExecMode::kWorkerPool));
    h.init(42);
    h.conn->start();

    // 1. When host rejects worker submission, Connection replies 503 and closes gracefully.
    h.host->setWorkerSubmissionEnabled(false);
    h.host->pushInbound("GET /compute HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->workerSubmitAttempts(), 1U);
    EXPECT_TRUE(h.host->submittedTasks().empty());
    const std::string errResp = h.host->takeOutbound();
    EXPECT_NE(errResp.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
    EXPECT_TRUE(h.host->writeShutdown());

    // 2. When host accepts worker submission, Connection leaves originLoop null
    // and step-4 close cancels the in-flight cooperative token.
    PlainConnectionHarness h2;
    ASSERT_TRUE(h2.router.addRoute(
        HttpMethod::kGet,
        "/compute",
        [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("done");
        },
        ExecMode::kWorkerPool));
    h2.init(99);
    h2.conn->start();
    h2.host->setWorkerSubmissionEnabled(true);
    h2.host->pushInbound("GET /compute HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h2.conn->handleEvent(kEventRead);

    ASSERT_EQ(h2.host->submittedTasks().size(), 1U);
    const auto& task = h2.host->submittedTasks().front();
    EXPECT_EQ(task.originLoop, nullptr);
    EXPECT_EQ(task.connId, 99U);
    EXPECT_EQ(task.requestSeq, 1U);
    ASSERT_NE(task.cancelToken, nullptr);
    EXPECT_FALSE(task.cancelToken->load());

    h2.conn->closeNow();
    EXPECT_TRUE(h2.conn->isClosed());
    EXPECT_TRUE(h2.host->channelClosed());
    EXPECT_TRUE(task.cancelToken->load());
}

TEST(ConnectionUnitTest, SyncTimerShortCircuitsWhenDeadlineUnchanged) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(60000);
    h.config.headerTimeout = std::chrono::milliseconds(10000);
    h.init();

    const auto t0 = h.host->now();
    h.conn->start();
    EXPECT_EQ(h.host->setTimerCalls(), 1U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);

    // First partial header chunk anchors headerDeadline at t1 + 10s.
    h.host->advance(std::chrono::milliseconds(1000));
    const auto expectedHeaderDeadline = h.host->now() + h.config.headerTimeout;
    h.host->pushInbound("GET /pi");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->setTimerCalls(), 2U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), expectedHeaderDeadline);

    // Subsequent partial header chunks do not change the active deadline:
    // syncTimer() must short-circuit without redundant host->setTimer() calls.
    h.host->advance(std::chrono::milliseconds(1000));
    h.host->pushInbound("ng ");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->setTimerCalls(), 2U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);

    h.host->advance(std::chrono::milliseconds(1000));
    h.host->pushInbound("HTTP/1.1\r\nHost: localhost\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->setTimerCalls(), 2U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
}

TEST(ConnectionUnitTest, SyncTimerShortCircuitsWhenNoDeadlinesAreConfigured) {
    PlainConnectionHarness h;
    h.config.handshakeTimeout = std::chrono::milliseconds(0);
    h.config.headerTimeout = std::chrono::milliseconds(0);
    h.config.bodyTimeout = std::chrono::milliseconds(0);
    h.config.idleTimeout = std::chrono::milliseconds(0);
    h.config.writeStallTimeout = std::chrono::milliseconds(0);
    h.config.shutdownTimeout = std::chrono::milliseconds(0);
    h.config.workerTimeout = std::chrono::milliseconds(0);
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/ping", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    h.init();

    h.conn->start();
    EXPECT_EQ(h.host->setTimerCalls(), 0U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);

    h.host->pushInbound("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_EQ(h.host->setTimerCalls(), 0U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
}

TEST(ConnectionUnitTest, TimerExpiryClearsCacheSoReArmingSameDeadlineIsNotSkipped) {
    // 1. Spurious/early expiry: host popped timer, Connection must re-arm the exact same deadline.
    {
        PlainConnectionHarness h;
        h.config.idleTimeout = std::chrono::milliseconds(5000);
        h.init();

        const auto t0 = h.host->now();
        h.conn->start();
        EXPECT_EQ(h.host->setTimerCalls(), 1U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);

        h.host->advance(std::chrono::milliseconds(2000));
        h.host->clearActiveTimerForSpuriousExpiry();
        h.conn->onTimerExpired(h.host->now());

        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_EQ(h.host->setTimerCalls(), 2U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);
    }

    // 2. Real header timeout whose tightened closeDeadline equals the expired headerDeadline.
    {
        PlainConnectionHarness h;
        h.config.headerTimeout = std::chrono::milliseconds(5000);
        h.config.shutdownTimeout = std::chrono::milliseconds(5000);
        h.config.writeStallTimeout = std::chrono::milliseconds(0);
        h.init();

        h.conn->start();
        const auto headerDeadline = h.host->now() + h.config.headerTimeout;
        h.host->pushInbound("GET /incomplete");
        h.conn->handleEvent(kEventRead);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), headerDeadline);
        const std::size_t callsBeforeExpiry = h.host->setTimerCalls();

        // Drain deadline matches headerDeadline exactly; block writes so 408 stays in kDrainingOutput
        // and syncTimer() computes earliest == closeDeadline == headerDeadline.
        h.host->beginDrain(headerDeadline);
        h.host->setBlockWrites(true);
        h.host->setNow(headerDeadline);
        ASSERT_TRUE(h.host->popDueTimer());
        h.conn->onTimerExpired(h.host->now());

        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_EQ(h.host->setTimerCalls(), callsBeforeExpiry + 1U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), headerDeadline);
    }
}

TEST(ConnectionUnitTest, PipelinedRequestsExceedingRoundCapScheduleContinuation) {
    PlainConnectionHarness h;
    std::size_t handledCount = 0;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/step", [&](RequestContext& ctx) {
        ++handledCount;
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    h.init();
    h.conn->start();

    std::string pipelined;
    for (int i = 0; i < 18; ++i) {
        pipelined += "GET /step HTTP/1.1\r\nHost: localhost\r\n\r\n";
    }
    h.host->pushInbound(pipelined);
    h.conn->handleEvent(kEventRead);

    EXPECT_EQ(handledCount, 16U);
    EXPECT_TRUE(h.host->continuationPending());
    EXPECT_EQ(h.host->scheduleContinuationCalls(), 1U);

    ASSERT_TRUE(h.host->consumeContinuation());
    h.conn->handleContinuation();
    EXPECT_EQ(handledCount, 18U);
    EXPECT_FALSE(h.host->continuationPending());
}

} // namespace
